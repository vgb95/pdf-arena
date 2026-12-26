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
#include "anacleto.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__aarch64__) || defined(__x86_64__)
#include <sys/mman.h>
#endif
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#if defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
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

// El intérprete de respaldo va siempre: el dispositivo lo usa cuando el JIT no
// puede compilar (presupuesto agotado, código que no encaja en el análisis de
// pila) y es el único camino en arquitecturas sin backend nativo.
#define JIT_INTERPRETE 1

// La comprobación de pila por empuje del código nativo es opt-in
// (-DJIT_COMPROBAR_PILA): cuesta una comparación por empuje y solo hace falta
// para depurar el generador. En las pruebas se activa sola.
#if defined(ANACLETO_PRUEBAS) && !defined(JIT_COMPROBAR_PILA)
#define JIT_COMPROBAR_PILA 1
#endif

// ------------------------------------------------------------------ límites

#define JIT_PILA_MAX 1024         // valores en la pila (la especificación exige 100)
#define JIT_CONTADORES 8          // contadores de bucle anidados como máximo
#define JIT_MAX_ITEMS 4000000     // nodos del árbol (el oráculo ronda el millón)
#define JIT_MAX_ANIDAMIENTO 64    // llaves anidadas
#define JIT_MAX_CODIGO (8u << 20)   // bytes de código generado (tope seguro en MAP_JIT)

// Firma del código nativo: recibe la pila de valores y su profundidad inicial
// (en elementos) y devuelve la profundidad final, o -1 si la pila falla.
typedef int64_t (*FnNativa)(double *pila, int64_t prof);

#define SIMB_PLAN_MAX 128
#define SIMB_INS_CONST 0  // distinto de todos los OP_* (que empiezan en 1)
#define SIMB_INS_SEL 250  // selección condicional: c ? a : b
#define JIT_PLAN_TRAMOS_MAX 4
#define JIT_PI 3.14159265358979323846

typedef struct {
    uint8_t op;  // SIMB_INS_CONST, SIMB_INS_SEL o OP_*
    int16_t a, b, c;
    double val;
} SimbIns;

// Bucle cuadrático con trampa trigonométrica reconocido en el grafo del plan:
//   while (zx*zx + zy*zy < R2)
//       tx = zx*zx - zy*zy + cx; ty = 2*zx*zy + cy;
//       if (sin(kx*tx) * sin(ky*ty) > U) tx = ESC;   // (o >= U, o la trampa en ty)
//       zx = tx; zy = ty; n += dn;
// Todos los valores se leen del propio grafo; no hay constantes de ningún PDF.
typedef struct {
    int activo;
    int modo2;        // 1: escape y contador condicional dentro de los slots
    int s_cx, s_cy, s_zx, s_zy, s_n;  // índices de slot [0..n_slots-1]
    int cond_es_le;   // 0: zx^2+zy^2 < R2, 1: <= R2
    int trap_es_ge;   // 0: sin*sin > U, 1: >= U
    int trap_en_zx;   // 1 si reemplaza tx por esc, 0 si reemplaza ty
    uint8_t abs_tx;   // 1 si tx = |zx^2 - zy^2| + cx (celta)
    uint8_t abs_ty;   // 1 si ty = |k_xy * zx * zy| + cy (barco)
    uint8_t abs_zy;   // 1 si ty = k_xy * zx * |zy| + cy (perpendicular)
    double k_xy;      // factor de zx*zy (2.0 en Mandelbrot clásico)
    double r2;        // umbral de escape
    double k_x, k_y;  // factores de escala dentro de sin(...)
    double u;         // umbral del producto sin(k_x*tx)*sin(k_y*ty)
    double esc;       // valor sustituto cuando salta la trampa
    double delta_n;   // incremento del contador
} SimbQuadTrig;

// Bucle cuadrático puro (Mandelbrot sin trampa trigonométrica) reconocido en el
// grafo: while (zx*zx + zy*zy < R2) { tx = zx*zx - zy*zy + cx;
// ty = k_xy*zx*zy + cy; zx = tx; zy = ty; n += dn; } (modo 1) o la misma
// iteración con escape y contador condicionales dentro de SEL (modo 2, forma de
// firmamento), con variantes |zx^2-zy^2|, |k*zx*zy| y k*zx*|zy|.
// Todo se lee del grafo: no hay constantes de ningún PDF.
typedef struct {
    int activo;
    int modo2;
    int s_cx, s_cy, s_zx, s_zy, s_n;  // índices de slot [0..n_slots-1]
    int cond_es_le;                  // 0: zx^2+zy^2 < R2, 1: <= R2
    uint8_t z_muerto;                // 1 si el bloque siguiente descarta zx y zy sin leerlos
    uint8_t abs_tx;                  // 1 si tx = |zx^2 - zy^2| + cx (celta)
    uint8_t abs_ty;                  // 1 si ty = |k_xy * zx * zy| + cy (barco)
    uint8_t abs_zy;                  // 1 si ty = k_xy * zx * |zy| + cy (perpendicular)
    double k_xy;                     // factor de zx*zy (2.0 en Mandelbrot clásico)
    double r2;                       // umbral de escape
    double delta_n;                  // incremento del contador
} SimbQuadPuro;

typedef struct {
    int n_slots;
    int n_ins;
    int cond_reg;
    int out_reg[16];
    uint8_t es_contador[16];
    int cont_cond[16];  // -1 si contador incondicional; >=0 si sel(cond, v+delta, v)
    double delta_contador[16];
    int n_estado;
    int estado_idx[16];
    SimbQuadTrig quad;
    SimbQuadPuro quad_puro;
    SimbIns ins[SIMB_PLAN_MAX];
} SimbPlan;

// Secuencia de rondas de Feistel por segmentos con módulo constante por tramo:
// (x, y) -> (y, ((f(y) op x) mod M)) donde f(y) es y^2 + k o c*y + k, y op es
// suma (+) o XOR (^). Se admiten módulos primos (Barrett/PM16) y potencias de 2
// (mod 2^b o &(2^b-1)). Un bucle NEON/AVX2 evalúa lotes de píxeles en paralelo.
#define JIT_RONDAS_SEG_MAX 16
#define RONDA_FLAG_LIN 1u
#define RONDA_FLAG_XOR 2u

typedef struct {
    uint16_t k;
    uint16_t c;  // coeficiente lineal si RONDA_FLAG_LIN; 0 si cuadrática
} RondaKC;

typedef struct {
    uint32_t modulo;
    uint32_t barrett_m;
    uint16_t bar16_M;   // floor(2^24 / P) para Barrett exacto en uint16
    uint16_t bar16_M2;  // floor(2^15 / P) para reducción final en uint16
    uint8_t es_pow2;    // 1 si modulo == (1u << pow2_b)
    uint8_t pow2_b;
    uint8_t solo_quad;  // 1 si todas las rondas del segmento son cuadráticas
    uint8_t solo_add;   // 1 si ninguna ronda del segmento usa XOR
    uint8_t bar16_ok;   // 1 si 1025 <= P <= 4095 y solo_add (exacto en uint16)
    int ini, fin;       // tramo [ini, fin) en kc[] / flags[]
} RondaSeg;

typedef struct {
    uint32_t modulo;       // módulo del primer segmento (dominio de entrada)
    uint32_t barrett_m;
    float inv_p_f;
    uint8_t pm_b;   // >0 si modulo = (1<<pm_b) - pm_c y 2 pliegues bastan (< 2*P)
    uint8_t pm_c;
    uint8_t pm_lazy;       // 1 si la reducción perezosa (un solo clamp final) es exacta
    uint8_t pre_es_cvi_id; // 1 si el prefijo solo hace (cvi, cvi) en el mismo orden
    uint8_t pm16_ok;       // 1 si P = 2^b - c (8 <= b <= 14) cierra en uint16 sin signo
    uint16_t pm16_mp;      // M * P con M = 2^(15 - b), 2^15 = pm16_mp + M * c
    uint16_t *pm16_sq;     // tabla opcional sq[v] = v^2 mod P (tamaño P, si P <= 4096)
    uint16_t *pm16_red;    // tabla opcional red[t] = t mod P (tamaño 3*P, si P <= 4096)
    uint16_t *claves;      // vista rápida si n_segs==1 && solo_quad && solo_add
    RondaKC *kc;           // parámetros (k, c) por ronda [n_rondas]
    uint8_t *flags;        // RONDA_FLAG_LIN | RONDA_FLAG_XOR por ronda [n_rondas]
    int n_rondas;
    int hay_pre_cvi;
    int n_segs;
    RondaSeg segs[JIT_RONDAS_SEG_MAX];
} JitRondas;

struct JitFunc {
    FnNativa fn;
    void *memoria;  // región ejecutable
    size_t tam;
    int bucles;     // tramos repetidos compilados como bucle (solo informativo)
    int tiene_plan;
    FnNativa fn_pre, fn_post;
    void *mem_pre, *mem_post;
    size_t tam_pre, tam_post;
    int n_tramos_plan;
    SimbPlan *planes[JIT_PLAN_TRAMOS_MAX];
    int plan_reps[JIT_PLAN_TRAMOS_MAX];
    FnNativa fn_plan[JIT_PLAN_TRAMOS_MAX];
    void *mem_plan[JIT_PLAN_TRAMOS_MAX];
    size_t tam_plan[JIT_PLAN_TRAMOS_MAX];
    FnNativa fn_entre[JIT_PLAN_TRAMOS_MAX];
    void *mem_entre[JIT_PLAN_TRAMOS_MAX];
    size_t tam_entre[JIT_PLAN_TRAMOS_MAX];
    JitRondas *rondas;
};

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
    size_t margen;  // bytes ya reservados por delante de n (ver codigo_hueco)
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

// Hueco de n bytes ya reservado: se escribe dentro sin volver a comprobar
// capacidad. El margen son los bytes reservados por delante de c->n; cuando no
// llega para n se reserva de una vez (al menos 64 bytes), no byte a byte.
static uint8_t *codigo_hueco(Codigo *c, size_t n) {
    if (c->error) return NULL;
    if (c->margen < n) {
        size_t reserva = n > 64 ? n : 64;
        if (c->n + reserva > JIT_MAX_CODIGO) reserva = n;  // no pasarse del tope
        codigo_reservar(c, reserva);
        if (c->error) return NULL;
        c->margen = reserva;
    }
    uint8_t *p = c->datos + c->n;
    c->n += n;
    c->margen -= n;
    return p;
}

#if defined(JIT_X86_64)
static void codigo8(Codigo *c, uint8_t v) {
    uint8_t *p = codigo_hueco(c, 1);
    if (p) *p = v;
}
#endif

static void codigo32(Codigo *c, uint32_t v) {
    uint8_t *p = codigo_hueco(c, 4);
    if (!p) return;
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

#if defined(JIT_X86_64)
static void codigo64(Codigo *c, uint64_t v) {
    uint8_t *p = codigo_hueco(c, 8);
    if (!p) return;
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}
#endif

#if defined(JIT_ARM64)
static void codigo_leer32(Codigo *c, size_t pos, uint32_t *v) {
    *v = (uint32_t)c->datos[pos] | ((uint32_t)c->datos[pos + 1] << 8) |
         ((uint32_t)c->datos[pos + 2] << 16) | ((uint32_t)c->datos[pos + 3] << 24);
}
#endif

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
    uint8_t salida_temprana;  // solo en IT_BUCLE: salir si la condición final es falsa
    uint8_t relleno;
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

static void bloque_libre_superficial(Bloque *b) {
    if (!b) return;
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

// Operadores por nombre. La tabla está ordenada alfabéticamente: al añadir o
// quitar un operador hay que mantener el orden, porque op_por_nombre() la busca
// por bisección.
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
    int lo = 0;
    int hi = (int)(sizeof TABLA_OPS / sizeof TABLA_OPS[0]) - 1;
    while (lo <= hi) {
        int medio = lo + (hi - lo) / 2;
        int orden = strcmp(nombre, TABLA_OPS[medio].nombre);
        if (orden == 0) return TABLA_OPS[medio].op;
        if (orden < 0) hi = medio - 1;
        else lo = medio + 1;
    }
    return -1;
}

static int bloque_anade(Analizador *a, Bloque *b, Item it) {
    if (a->items >= (size_t)JIT_MAX_ITEMS) {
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
    if (leer_token(&a).tipo != TK_FIN) {  // basura (o una llave suelta) al final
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

// ------------------------------------------------------------------ equivalencia simbólica de pasos
//
// Algunos flujos desenrollados repiten el mismo paso miles de veces escrito de
// formas equivalentes (exch antes de add/mul, roll con giro opuesto, 0 index en
// vez de dup, sub como neg add, gt como exch lt, etc.). Una pasada lineal por
// tramos terminados en IT_IF ejecuta simbólicamente cada tramo sobre una pila
// virtual de entrada, normaliza las expresiones en un DAG (hash-consing) y
// fusiona tramos consecutivos con la misma semántica en un único IT_BUCLE.
// Además, si el prefijo de condición deja intactas todas las ranuras de entrada,
// el bucle puede salir en cuanto la condición sea falsa (punto fijo).

#define SIMB_PROF_ENT 16
#define SIMB_PILA_MAX 64
#define SIMB_NODOS_MAX 512
#define SIMB_TABLA (1 << 10)  // potencia de 2 >= 2 * SIMB_NODOS_MAX

enum {
    SN_VAR = 1,
    SN_CONST,
    SN_OP1,
    SN_OP2,
    SN_SEL,
};

typedef struct {
    uint8_t tipo;
    uint8_t op;
    int32_t a, b, c;
    uint64_t val_bits;  // solo SN_CONST
} SimbNodo;

typedef struct {
    SimbNodo nodos[SIMB_NODOS_MAX];
    int n_nodos;
    int tabla[SIMB_TABLA];  // índice+1, 0 = vacío
    int error;
} SimbArena;

typedef struct {
    int32_t pila[SIMB_PILA_MAX];
    int d;
    int base;  // índice en la pila del slot más bajo de entrada
} SimbEstado;

typedef struct {
    int valida;
    int pura_cond;  // 1 si el prefijo antes de IT_IF deja intactas las ranuras
    int n_in;       // ranuras de entrada tocadas desde el fondo de la muestra
    int n_out;      // profundidad final
    int32_t cond;
    int32_t out[SIMB_PILA_MAX];
    uint64_t hash;
} SimbFirma;

static uint64_t simb_mezcla(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 0x100000001b3ull;
    h ^= h >> 29;
    return h;
}

static void simb_arena_init(SimbArena *ar) {
    ar->n_nodos = 0;
    memset(ar->tabla, 0, sizeof ar->tabla);
    ar->error = 0;
}

static int32_t simb_interna(SimbArena *ar, SimbNodo n) {
    uint64_t h = 0xcbf29ce484222325ull;
    h = simb_mezcla(h, n.tipo);
    h = simb_mezcla(h, n.op);
    h = simb_mezcla(h, (uint64_t)(uint32_t)n.a);
    h = simb_mezcla(h, (uint64_t)(uint32_t)n.b);
    h = simb_mezcla(h, (uint64_t)(uint32_t)n.c);
    h = simb_mezcla(h, n.val_bits);
    size_t pos = (size_t)h & (SIMB_TABLA - 1);
    for (size_t k = 0; k < SIMB_TABLA; k++) {
        int e = ar->tabla[pos];
        if (!e) break;
        const SimbNodo *o = &ar->nodos[e - 1];
        if (o->tipo == n.tipo && o->op == n.op && o->a == n.a && o->b == n.b &&
            o->c == n.c && o->val_bits == n.val_bits)
            return e - 1;
        pos = (pos + 1) & (SIMB_TABLA - 1);
    }
    if (ar->n_nodos >= SIMB_NODOS_MAX) {
        ar->error = 1;
        return -1;
    }
    int32_t id = ar->n_nodos++;
    ar->nodos[id] = n;
    ar->tabla[pos] = id + 1;
    return id;
}

static int32_t simb_const(SimbArena *ar, double v) {
    if (v == 0.0) v = 0.0;  // normaliza -0.0 -> +0.0
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);
    return simb_interna(ar, (SimbNodo){SN_CONST, 0, 0, 0, 0, bits});
}

static int simb_es_const(const SimbArena *ar, int32_t id, double *v) {
    if (id < 0 || ar->nodos[id].tipo != SN_CONST) return 0;
    if (v) memcpy(v, &ar->nodos[id].val_bits, sizeof *v);
    return 1;
}

static int32_t simb_op2(SimbArena *ar, uint8_t op, int32_t a, int32_t b);

static int32_t simb_op1(SimbArena *ar, uint8_t op, int32_t a) {
    if (ar->error || a < 0) return -1;
    double ca = 0;
    if (op == OP_NEG) {
        if (simb_es_const(ar, a, &ca)) return simb_const(ar, -ca);
        if (ar->nodos[a].tipo == SN_OP1 && ar->nodos[a].op == OP_NEG) return ar->nodos[a].a;
        // Normaliza -(a + b) -> (-a) + (-b), así `sub neg` coincide con `exch sub`.
        if (ar->nodos[a].tipo == SN_OP2 && ar->nodos[a].op == OP_ADD)
            return simb_op2(ar, OP_ADD, simb_op1(ar, OP_NEG, ar->nodos[a].a),
                            simb_op1(ar, OP_NEG, ar->nodos[a].b));
    } else if (op == OP_ABS) {
        if (simb_es_const(ar, a, &ca)) return simb_const(ar, fabs(ca));
        if (ar->nodos[a].tipo == SN_OP1 && ar->nodos[a].op == OP_NEG)
            return simb_op1(ar, OP_ABS, ar->nodos[a].a);
        if (ar->nodos[a].tipo == SN_OP1 && ar->nodos[a].op == OP_ABS)
            return a;
    } else if (op == OP_NOT) {
        if (simb_es_const(ar, a, &ca)) return simb_const(ar, ca == 0.0 ? 1.0 : 0.0);
        // Normaliza comparaciones negadas (p. ej. `ge not` -> `lt`, `le not` -> `gt`).
        if (ar->nodos[a].tipo == SN_OP2) {
            uint8_t inv = 0;
            switch (ar->nodos[a].op) {
            case OP_LT: inv = OP_GE; break;
            case OP_LE: inv = OP_GT; break;
            case OP_GT: inv = OP_LE; break;
            case OP_GE: inv = OP_LT; break;
            case OP_EQ: inv = OP_NE; break;
            case OP_NE: inv = OP_EQ; break;
            default: break;
            }
            if (inv) return simb_op2(ar, inv, ar->nodos[a].a, ar->nodos[a].b);
        }
    } else if (op == OP_SIN && simb_es_const(ar, a, &ca)) {
        return simb_const(ar, sin(ca * (JIT_PI / 180.0)));
    } else if (op == OP_COS && simb_es_const(ar, a, &ca)) {
        return simb_const(ar, cos(ca * (JIT_PI / 180.0)));
    } else if (op == OP_CVR) {
        return a;
    }
    return simb_interna(ar, (SimbNodo){SN_OP1, op, a, 0, 0, 0});
}

static int32_t simb_sel(SimbArena *ar, int32_t cond, int32_t a, int32_t b) {
    if (ar->error || cond < 0 || a < 0 || b < 0) return -1;
    if (a == b) return a;
    double cc = 0;
    if (simb_es_const(ar, cond, &cc)) return (cc != 0.0 && cc == cc) ? a : b;
    return simb_interna(ar, (SimbNodo){SN_SEL, 0, cond, a, b, 0});
}

static int32_t simb_op2(SimbArena *ar, uint8_t op, int32_t a, int32_t b) {
    if (ar->error || a < 0 || b < 0) return -1;
    // Normaliza sustracción a suma con negado (sub == neg add).
    if (op == OP_SUB) return simb_op2(ar, OP_ADD, a, simb_op1(ar, OP_NEG, b));
    // Normaliza gt/ge a lt/le intercambiando operandos.
    if (op == OP_GT) { op = OP_LT; int32_t t = a; a = b; b = t; }
    else if (op == OP_GE) { op = OP_LE; int32_t t = a; a = b; b = t; }

    double ca = 0, cb = 0;
    int ka = simb_es_const(ar, a, &ca);
    int kb = simb_es_const(ar, b, &cb);
    if (ka && kb) {
        switch (op) {
        case OP_ADD: return simb_const(ar, ca + cb);
        case OP_MUL: return simb_const(ar, ca * cb);
        case OP_LT: return simb_const(ar, ca < cb ? 1.0 : 0.0);
        case OP_LE: return simb_const(ar, ca <= cb ? 1.0 : 0.0);
        case OP_EQ: return simb_const(ar, ca == cb ? 1.0 : 0.0);
        case OP_NE: return simb_const(ar, ca != cb ? 1.0 : 0.0);
        default: break;
        }
    }
    if (op == OP_ADD) {
        if (ka && ca == 0.0) return b;
        if (kb && cb == 0.0) return a;
        // Normaliza `dup add` -> `2 mul` (exacto en IEEE-754).
        if (a == b) return simb_op2(ar, OP_MUL, simb_const(ar, 2.0), a);
    } else if (op == OP_MUL) {
        if (ka && ca == 1.0) return b;
        if (kb && cb == 1.0) return a;
    }
    // Orden canónico para operadores conmutativos.
    if (op == OP_ADD || op == OP_MUL || op == OP_EQ || op == OP_NE ||
        op == OP_AND || op == OP_OR || op == OP_XOR) {
        if (a > b) { int32_t t = a; a = b; b = t; }
    }
    return simb_interna(ar, (SimbNodo){SN_OP2, op, a, b, 0, 0});
}

static int simb_entero(const SimbArena *ar, int32_t id, int64_t *v) {
    double x;
    if (!simb_es_const(ar, id, &x)) return 0;
    if (!(x >= -1e9 && x <= 1e9) || x != floor(x)) return 0;
    *v = (int64_t)x;
    return 1;
}

static int simb_ejecutar_items(SimbArena *ar, const Item *items, int n, SimbEstado *st) {
    for (int i = 0; i < n; i++) {
        const Item *it = &items[i];
        if (it->tipo == IT_NUM) {
            if (st->d >= SIMB_PILA_MAX) return 0;
            int32_t c = simb_const(ar, it->num);
            if (c < 0) return 0;
            st->pila[st->d++] = c;
            continue;
        }
        if (it->tipo == IT_IF && it->a) {
            if (st->d < 1) return 0;
            int32_t cond = st->pila[--st->d];
            SimbEstado rama = *st;
            if (!simb_ejecutar_items(ar, it->a->items, it->a->n, &rama)) return 0;
            if (rama.d != st->d) return 0;
            for (int j = 0; j < st->d; j++)
                st->pila[j] = simb_sel(ar, cond, rama.pila[j], st->pila[j]);
            if (ar->error) return 0;
            continue;
        }
        if (it->tipo == IT_IFELSE && it->a && it->b) {
            if (st->d < 1) return 0;
            int32_t cond = st->pila[--st->d];
            SimbEstado ra = *st, rb = *st;
            if (!simb_ejecutar_items(ar, it->a->items, it->a->n, &ra)) return 0;
            if (!simb_ejecutar_items(ar, it->b->items, it->b->n, &rb)) return 0;
            if (ra.d != rb.d) return 0;
            st->d = ra.d;
            for (int j = 0; j < st->d; j++)
                st->pila[j] = simb_sel(ar, cond, ra.pila[j], rb.pila[j]);
            if (ar->error) return 0;
            continue;
        }
        if (it->tipo != IT_OP) return 0;
        switch (it->op) {
        case OP_TRUE:
        case OP_FALSE:
            if (st->d >= SIMB_PILA_MAX) return 0;
            st->pila[st->d++] = simb_const(ar, it->op == OP_TRUE ? 1.0 : 0.0);
            break;
        case OP_DUP:
            if (st->d < 1 || st->d >= SIMB_PILA_MAX) return 0;
            st->pila[st->d] = st->pila[st->d - 1];
            st->d++;
            break;
        case OP_POP:
            if (st->d < 1) return 0;
            st->d--;
            break;
        case OP_EXCH:
            if (st->d < 2) return 0;
            { int32_t t = st->pila[st->d - 1]; st->pila[st->d - 1] = st->pila[st->d - 2]; st->pila[st->d - 2] = t; }
            break;
        case OP_INDEX: {
            if (st->d < 1) return 0;
            int64_t k = 0;
            if (!simb_entero(ar, st->pila[st->d - 1], &k)) return 0;
            st->d--;
            if (k < 0 || k >= st->d || st->d >= SIMB_PILA_MAX) return 0;
            st->pila[st->d] = st->pila[st->d - 1 - (int)k];
            st->d++;
            break;
        }
        case OP_COPY: {
            if (st->d < 1) return 0;
            int64_t k = 0;
            if (!simb_entero(ar, st->pila[st->d - 1], &k)) return 0;
            st->d--;
            if (k < 0 || k > st->d || st->d + k > SIMB_PILA_MAX) return 0;
            int base = st->d - (int)k;
            for (int64_t j = 0; j < k; j++) st->pila[st->d++] = st->pila[base + (int)j];
            break;
        }
        case OP_ROLL: {
            if (st->d < 2) return 0;
            int64_t m = 0, j = 0;
            if (!simb_entero(ar, st->pila[st->d - 2], &m) ||
                !simb_entero(ar, st->pila[st->d - 1], &j))
                return 0;
            st->d -= 2;
            if (m < 0 || m > st->d) return 0;
            if (m == 0) break;
            j %= m;
            if (j < 0) j += m;
            if (j == 0) break;
            int32_t tmp[SIMB_PILA_MAX];
            int base = st->d - (int)m;
            for (int64_t q = 0; q < m; q++)
                tmp[(q + j) % m] = st->pila[base + (int)q];
            for (int64_t q = 0; q < m; q++) st->pila[base + (int)q] = tmp[q];
            break;
        }
        case OP_NEG: case OP_ABS: case OP_NOT: case OP_CVR: case OP_CVI:
        case OP_SQRT: case OP_SIN: case OP_COS: case OP_LN: case OP_LOG:
        case OP_CEILING: case OP_FLOOR: case OP_ROUND: case OP_TRUNCATE:
            if (st->d < 1) return 0;
            st->pila[st->d - 1] = simb_op1(ar, it->op, st->pila[st->d - 1]);
            break;
        default:
            if (st->d < 2) return 0;
            st->pila[st->d - 2] = simb_op2(ar, it->op, st->pila[st->d - 2], st->pila[st->d - 1]);
            st->d--;
            break;
        }
        if (ar->error) return 0;
    }
    return 1;
}

static void simb_calcular_firma(const Item *items, int n, SimbFirma *f) {
    memset(f, 0, sizeof *f);
    if (n < 2) return;
    if (items[n - 1].tipo != IT_IF && items[n - 1].tipo != IT_IFELSE) return;
    SimbArena ar;
    simb_arena_init(&ar);
    SimbEstado st;
    st.d = SIMB_PROF_ENT;
    st.base = SIMB_PROF_ENT;
    int32_t vars[SIMB_PROF_ENT];
    for (int i = 0; i < SIMB_PROF_ENT; i++) {
        vars[i] = simb_interna(&ar, (SimbNodo){SN_VAR, 0, i, 0, 0, 0});
        st.pila[i] = vars[i];
    }

    // 1. Modo clásico: prefijo puro y un único IT_IF final con condición pura.
    int clasico = 0;
    if (items[n - 1].tipo == IT_IF && items[n - 1].a) {
        if (simb_ejecutar_items(&ar, items, n - 1, &st) && st.d == SIMB_PROF_ENT + 1) {
            int pura = 1;
            for (int i = 0; i < SIMB_PROF_ENT; i++) {
                if (st.pila[i] != vars[i]) { pura = 0; break; }
            }
            if (pura) {
                int32_t c_tmp = st.pila[--st.d];
                if (simb_ejecutar_items(&ar, items[n - 1].a->items, items[n - 1].a->n, &st) &&
                    st.d == SIMB_PROF_ENT) {
                    f->cond = c_tmp;
                    f->pura_cond = 1;
                    clasico = 1;
                }
            }
        }
    }

    // 2. Respaldo general (Modo 2), igual que construir_simb_plan: varios
    //    IT_IF/IT_IFELSE seguidos, como ORACULO_PASO + trampa de firmamento.
    if (!clasico) {
        simb_arena_init(&ar);
        st.d = SIMB_PROF_ENT;
        st.base = SIMB_PROF_ENT;
        for (int i = 0; i < SIMB_PROF_ENT; i++) {
            vars[i] = simb_interna(&ar, (SimbNodo){SN_VAR, 0, i, 0, 0, 0});
            st.pila[i] = vars[i];
        }
        if (!simb_ejecutar_items(&ar, items, n, &st)) return;
        if (st.d != SIMB_PROF_ENT) return;
        int cambio = 0;
        for (int i = 0; i < SIMB_PROF_ENT; i++) {
            if (st.pila[i] != vars[i]) { cambio = 1; break; }
        }
        if (!cambio) return;
        f->cond = -1;
        f->pura_cond = 0;
    }
    f->n_in = SIMB_PROF_ENT;
    f->n_out = st.d;
    for (int i = 0; i < st.d; i++) f->out[i] = st.pila[i];

    // Serializa el DAG canónico (orden DFS desde cond y out[]) en un hash de
    // 64 bits robusto. Se usa un mapa de visitados para asignar IDs canónicos.
    int32_t mapa[SIMB_NODOS_MAX];
    for (int i = 0; i < ar.n_nodos; i++) mapa[i] = -1;
    int proximo = 0;
    uint64_t h = 0xcbf29ce484222325ull;
    int32_t pila_dfs[SIMB_NODOS_MAX * 4];
    int n_dfs = 0;
    int32_t raices[SIMB_PILA_MAX + 1];
    int nr = 0;
    if (f->cond >= 0) raices[nr++] = f->cond;
    for (int i = 0; i < f->n_out; i++) raices[nr++] = f->out[i];
    for (int r = 0; r < nr; r++) {
        pila_dfs[n_dfs++] = raices[r];
        while (n_dfs > 0) {
            if (n_dfs >= (int)(sizeof pila_dfs / sizeof pila_dfs[0]) - 2) return;
            int32_t id = pila_dfs[n_dfs - 1];
            if (mapa[id] >= 0) {
                n_dfs--;
                h = simb_mezcla(h, (uint64_t)(uint32_t)mapa[id]);
                continue;
            }
            const SimbNodo *nd = &ar.nodos[id];
            if (nd->tipo == SN_OP1 && mapa[nd->a] < 0) {
                pila_dfs[n_dfs++] = nd->a;
                continue;
            }
            if (nd->tipo == SN_OP2) {
                if (mapa[nd->a] < 0) { pila_dfs[n_dfs++] = nd->a; continue; }
                if (mapa[nd->b] < 0) { pila_dfs[n_dfs++] = nd->b; continue; }
            }
            if (nd->tipo == SN_SEL) {
                if (mapa[nd->a] < 0) { pila_dfs[n_dfs++] = nd->a; continue; }
                if (mapa[nd->b] < 0) { pila_dfs[n_dfs++] = nd->b; continue; }
                if (mapa[nd->c] < 0) { pila_dfs[n_dfs++] = nd->c; continue; }
            }
            n_dfs--;
            mapa[id] = proximo++;
            h = simb_mezcla(h, nd->tipo);
            h = simb_mezcla(h, nd->op);
            if (nd->tipo == SN_VAR) h = simb_mezcla(h, (uint64_t)(uint32_t)nd->a);
            else if (nd->tipo == SN_CONST) h = simb_mezcla(h, nd->val_bits);
            else if (nd->tipo == SN_OP1) h = simb_mezcla(h, (uint64_t)(uint32_t)mapa[nd->a]);
            else if (nd->tipo == SN_OP2) {
                h = simb_mezcla(h, (uint64_t)(uint32_t)mapa[nd->a]);
                h = simb_mezcla(h, (uint64_t)(uint32_t)mapa[nd->b]);
            } else if (nd->tipo == SN_SEL) {
                h = simb_mezcla(h, (uint64_t)(uint32_t)mapa[nd->a]);
                h = simb_mezcla(h, (uint64_t)(uint32_t)mapa[nd->b]);
                h = simb_mezcla(h, (uint64_t)(uint32_t)mapa[nd->c]);
            }
        }
        h = simb_mezcla(h, 0xffu);
    }
    f->hash = h;
    f->valida = 1;
}

static int simb_node_marca_vars(const SimbArena *ar, int32_t root, uint32_t *mask) {
    if (root < 0 || root >= ar->n_nodos) return 0;
    int32_t st[SIMB_NODOS_MAX];
    uint8_t vis[SIMB_NODOS_MAX];
    memset(vis, 0, (size_t)ar->n_nodos);
    int sp = 0;
    st[sp++] = root;
    while (sp > 0) {
        int32_t id = st[--sp];
        if (vis[id]) continue;
        vis[id] = 1;
        const SimbNodo *nd = &ar->nodos[id];
        if (nd->tipo == SN_VAR) {
            if (nd->a >= 0 && nd->a < SIMB_PROF_ENT) *mask |= (1u << nd->a);
        } else if (nd->tipo == SN_OP1) {
            if (nd->op != OP_NEG && nd->op != OP_ABS &&
                nd->op != OP_SIN && nd->op != OP_COS && nd->op != OP_SQRT)
                return 0;
            if (sp >= SIMB_NODOS_MAX) return 0;
            st[sp++] = nd->a;
        } else if (nd->tipo == SN_OP2) {
            switch (nd->op) {
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            case OP_LT: case OP_LE: case OP_GT: case OP_GE:
            case OP_EQ: case OP_NE:
                break;
            default:
                return 0;
            }
            if (sp + 2 > SIMB_NODOS_MAX) return 0;
            st[sp++] = nd->a;
            st[sp++] = nd->b;
        } else if (nd->tipo == SN_SEL) {
            if (sp + 3 > SIMB_NODOS_MAX) return 0;
            st[sp++] = nd->a;
            st[sp++] = nd->b;
            st[sp++] = nd->c;
        } else if (nd->tipo != SN_CONST) {
            return 0;
        }
    }
    return 1;
}

static int simb_emitir_nodo(const SimbArena *ar, int32_t id, int min_var,
                            int *mapa, SimbPlan *pl) {
    if (mapa[id] >= 0) return mapa[id];
    const SimbNodo *nd = &ar->nodos[id];
    if (nd->tipo == SN_VAR) {
        int r = nd->a - min_var;
        mapa[id] = r;
        return r;
    }
    if (pl->n_slots + pl->n_ins >= SIMB_PLAN_MAX) return -1;
    SimbIns ins;
    memset(&ins, 0, sizeof ins);
    if (nd->tipo == SN_CONST) {
        double v;
        memcpy(&v, &nd->val_bits, sizeof v);
        ins.op = SIMB_INS_CONST;
        ins.val = v;
    } else if (nd->tipo == SN_OP1) {
        int ra = simb_emitir_nodo(ar, nd->a, min_var, mapa, pl);
        if (ra < 0) return -1;
        ins.op = nd->op;
        ins.a = (int16_t)ra;
    } else if (nd->tipo == SN_OP2) {
        int ra = simb_emitir_nodo(ar, nd->a, min_var, mapa, pl);
        int rb = simb_emitir_nodo(ar, nd->b, min_var, mapa, pl);
        if (ra < 0 || rb < 0) return -1;
        ins.op = nd->op;
        ins.a = (int16_t)ra;
        ins.b = (int16_t)rb;
    } else if (nd->tipo == SN_SEL) {
        int ra = simb_emitir_nodo(ar, nd->a, min_var, mapa, pl);
        int rb = simb_emitir_nodo(ar, nd->b, min_var, mapa, pl);
        int rc = simb_emitir_nodo(ar, nd->c, min_var, mapa, pl);
        if (ra < 0 || rb < 0 || rc < 0) return -1;
        ins.op = SIMB_INS_SEL;
        ins.a = (int16_t)ra;
        ins.b = (int16_t)rb;
        ins.c = (int16_t)rc;
    } else {
        return -1;
    }
    if (pl->n_slots + pl->n_ins >= SIMB_PLAN_MAX) return -1;
    int dst = pl->n_slots + pl->n_ins;
    pl->ins[pl->n_ins++] = ins;
    mapa[id] = dst;
    return dst;
}

static int simb_es_contador_node(const SimbArena *ar, int32_t out_id, int32_t var_id,
                                 double *delta_out, int32_t *cond_out) {
    *cond_out = -1;
    int32_t expr = out_id;
    if (ar->nodos[out_id].tipo == SN_SEL) {
        if (ar->nodos[out_id].c == var_id) {
            *cond_out = ar->nodos[out_id].a;
            expr = ar->nodos[out_id].b;
        } else {
            return 0;
        }
    }
    const SimbNodo *nd = &ar->nodos[expr];
    if (nd->tipo != SN_OP2 || nd->op != OP_ADD) return 0;
    double cval = 0.0;
    if (nd->a == var_id && simb_es_const(ar, nd->b, &cval)) {
        *delta_out = cval;
    } else if (nd->b == var_id && simb_es_const(ar, nd->a, &cval)) {
        *delta_out = cval;
    } else {
        return 0;
    }
    return isfinite(*delta_out) && *delta_out != 0.0 && fabs(*delta_out) <= 1e6 &&
           (double)(int)(*delta_out) == *delta_out;
}

// ------------------------------------------------------------------ reconocimiento del bucle cuadrático
//
// Todo se comprueba sobre el grafo ya emitido del plan (pl->ins), sin mirar el
// PDF de origen: se aceptan las formas equivalentes normales (conmutatividad,
// 2*x*y == x*y + x*y, x^2 - y^2 == x^2 + (-y^2), sin*t sin en cualquier orden y
// comparaciones con los operandos invertidos). Si algo no encaja al 100 %, el
// plan se ejecuta con el intérprete general.

#define SIMB_FACT_MAX 8
#define SIMB_TERM_MAX 8

typedef struct {
    int reg[SIMB_FACT_MAX];  // factores no constantes
    int n;
    double coef;             // producto de constantes y signos
} SimbProd;

// Instrucción que produce el registro r, o NULL si r es un slot de entrada.
static const SimbIns *simb_ins_de(const SimbPlan *pl, int r) {
    if (r < pl->n_slots || r >= pl->n_slots + pl->n_ins) return NULL;
    return &pl->ins[r - pl->n_slots];
}

static int simb_reg_const(const SimbPlan *pl, int r, double *v) {
    const SimbIns *in = simb_ins_de(pl, r);
    if (!in || in->op != SIMB_INS_CONST) return 0;
    if (v) *v = in->val;
    return 1;
}

// Descompone un producto (con negaciones y constantes intercaladas) en factores
// no constantes y un coeficiente global.
static int simb_prod_rec(const SimbPlan *pl, int r, SimbProd *p, int prof) {
    if (prof > 16) return 0;
    double cv;
    if (simb_reg_const(pl, r, &cv)) { p->coef *= cv; return 1; }
    const SimbIns *in = simb_ins_de(pl, r);
    if (in && in->op == OP_MUL)
        return simb_prod_rec(pl, in->a, p, prof + 1) &&
               simb_prod_rec(pl, in->b, p, prof + 1);
    if (in && in->op == OP_NEG) {
        p->coef = -p->coef;
        return simb_prod_rec(pl, in->a, p, prof + 1);
    }
    if (p->n >= SIMB_FACT_MAX) return 0;
    p->reg[p->n++] = r;
    return 1;
}

static int simb_prod(const SimbPlan *pl, int r, SimbProd *p) {
    p->n = 0;
    p->coef = 1.0;
    return simb_prod_rec(pl, r, p, 0);
}

// Descompone una suma en sus términos aditivos.
static int simb_suma(const SimbPlan *pl, int r, int *regs, int *n) {
    int cola[2 * SIMB_TERM_MAX];
    int nc = 0;
    *n = 0;
    cola[nc++] = r;
    while (nc > 0) {
        int x = cola[--nc];
        const SimbIns *in = simb_ins_de(pl, x);
        if (in && in->op == OP_ADD) {
            if (nc + 2 > 2 * SIMB_TERM_MAX) return 0;
            cola[nc++] = in->a;
            cola[nc++] = in->b;
        } else {
            if (*n >= SIMB_TERM_MAX) return 0;
            regs[(*n)++] = x;
        }
    }
    return 1;
}

// Término c * var^2.
static int simb_term_cuadrado(const SimbPlan *pl, int r, int var, double *coef) {
    SimbProd p;
    if (!simb_prod(pl, r, &p)) return 0;
    if (p.n != 2 || p.reg[0] != var || p.reg[1] != var) return 0;
    *coef = p.coef;
    return 1;
}

// Término c * slot.
static int simb_term_slot(const SimbPlan *pl, int r, int slot, double *coef) {
    SimbProd p;
    if (!simb_prod(pl, r, &p)) return 0;
    if (p.n != 1 || p.reg[0] != slot) return 0;
    *coef = p.coef;
    return 1;
}

// Diferencia de cuadrados: zx^2 - zy^2 (o zy^2 - zx^2 si permitir_inv != 0).
static int simb_match_diff_sq(const SimbPlan *pl, int r, int zx, int zy, int permitir_inv) {
    int t[SIMB_TERM_MAX];
    int n;
    if (!simb_suma(pl, r, t, &n)) return 0;
    double ax = 0.0, ay = 0.0;
    for (int i = 0; i < n; i++) {
        double c;
        if (simb_term_cuadrado(pl, t[i], zx, &c)) { ax += c; continue; }
        if (simb_term_cuadrado(pl, t[i], zy, &c)) { ay += c; continue; }
        return 0;
    }
    if (ax == 1.0 && ay == -1.0) return 1;
    return permitir_inv && ax == -1.0 && ay == 1.0;
}

// Término c * zx * zy con OP_ABS opcional exterior (barco) o sobre zy (perpendicular).
static int simb_term_prod_xy(const SimbPlan *pl, int r, int zx, int zy,
                             double *coef, uint8_t *abs_ty, uint8_t *abs_zy) {
    const SimbIns *in = simb_ins_de(pl, r);
    int inner = r;
    int outer_abs = 0;
    if (in && in->op == OP_ABS) {
        outer_abs = 1;
        inner = in->a;
    }
    SimbProd p;
    if (!simb_prod(pl, inner, &p) || p.n != 2) return 0;
    int r0 = p.reg[0], r1 = p.reg[1];
    const SimbIns *i0 = simb_ins_de(pl, r0);
    const SimbIns *i1 = simb_ins_de(pl, r1);
    int a0 = (i0 && i0->op == OP_ABS);
    int a1 = (i1 && i1->op == OP_ABS);
    int v0 = a0 ? i0->a : r0;
    int v1 = a1 ? i1->a : r1;
    if (!((v0 == zx && v1 == zy) || (v0 == zy && v1 == zx))) return 0;
    int ax = (v0 == zx) ? a0 : a1;
    int ay = (v0 == zy) ? a0 : a1;
    if (outer_abs) {
        if (ax || ay) return 0;
        *coef = fabs(p.coef);
        *abs_ty = 1;
        *abs_zy = 0;
        return 1;
    }
    if (ax && ay) {
        if (p.coef <= 0.0) return 0;
        *coef = p.coef;
        *abs_ty = 1;
        *abs_zy = 0;
        return 1;
    }
    if (ax) return 0;
    *coef = p.coef;
    *abs_ty = 0;
    *abs_zy = (uint8_t)ay;
    return 1;
}

// zx^2 - zy^2 + cx, o |zx^2 - zy^2| + cx (celta).
static int simb_match_tx(const SimbPlan *pl, int r, int zx, int zy, int cx, uint8_t *abs_tx) {
    int t[SIMB_TERM_MAX];
    int n;
    if (!simb_suma(pl, r, t, &n)) return 0;
    double ax = 0.0, ay = 0.0, ac = 0.0;
    int vio_abs = 0;
    for (int i = 0; i < n; i++) {
        double c;
        const SimbIns *in = simb_ins_de(pl, t[i]);
        if (in && in->op == OP_ABS) {
            if (vio_abs || !simb_match_diff_sq(pl, in->a, zx, zy, 1)) return 0;
            vio_abs = 1;
            continue;
        }
        if (simb_term_cuadrado(pl, t[i], zx, &c)) { ax += c; continue; }
        if (simb_term_cuadrado(pl, t[i], zy, &c)) { ay += c; continue; }
        if (simb_term_slot(pl, t[i], cx, &c)) { ac += c; continue; }
        return 0;
    }
    if (ac != 1.0) return 0;
    if (vio_abs) {
        if (ax != 0.0 || ay != 0.0) return 0;
        *abs_tx = 1;
        return 1;
    }
    *abs_tx = 0;
    return ax == 1.0 && ay == -1.0;
}

// k*zx*zy + cy, aceptando k finito no nulo, x*y + x*y, |k*zx*zy| y k*zx*|zy|.
static int simb_match_ty(const SimbPlan *pl, int r, int zx, int zy, int cy,
                         double *k_xy, uint8_t *abs_ty, uint8_t *abs_zy) {
    int t[SIMB_TERM_MAX];
    int n;
    if (!simb_suma(pl, r, t, &n)) return 0;
    double ac = 0.0;
    int n_xy = 0;
    double k_sum = 0.0;
    uint8_t aty = 0, azy = 0;
    for (int i = 0; i < n; i++) {
        double c;
        uint8_t ty_i = 0, zy_i = 0;
        if (simb_term_prod_xy(pl, t[i], zx, zy, &c, &ty_i, &zy_i)) {
            if (n_xy > 0 && (ty_i != aty || zy_i != azy)) return 0;
            aty = ty_i;
            azy = zy_i;
            k_sum += c;
            n_xy++;
            continue;
        }
        if (simb_term_slot(pl, t[i], cy, &c)) { ac += c; continue; }
        return 0;
    }
    if (n_xy == 0 || ac != 1.0 || !isfinite(k_sum) || k_sum == 0.0) return 0;
    *k_xy = k_sum;
    *abs_ty = aty;
    *abs_zy = azy;
    return 1;
}

// zx^2 + zy^2.
static int simb_match_mag(const SimbPlan *pl, int r, int zx, int zy) {
    int t[SIMB_TERM_MAX];
    int n;
    if (!simb_suma(pl, r, t, &n)) return 0;
    double ax = 0.0, ay = 0.0;
    for (int i = 0; i < n; i++) {
        double c;
        if (simb_term_cuadrado(pl, t[i], zx, &c)) { ax += c; continue; }
        if (simb_term_cuadrado(pl, t[i], zy, &c)) { ay += c; continue; }
        return 0;
    }
    return ax == 1.0 && ay == 1.0;
}

static int simb_cmp(const SimbPlan *pl, int r, uint8_t *op, int *a, int *b) {
    const SimbIns *in = simb_ins_de(pl, r);
    if (!in) return 0;
    if (in->op != OP_LT && in->op != OP_LE && in->op != OP_GT && in->op != OP_GE)
        return 0;
    *op = in->op;
    *a = in->a;
    *b = in->b;
    return 1;
}

// Condición de escape: zx^2 + zy^2 {<,<=} R2 (o R2 {>,>=} zx^2 + zy^2).
static int simb_match_escape(const SimbPlan *pl, int r, int zx, int zy,
                             double *r2, int *es_le) {
    uint8_t op;
    int a, b;
    if (!simb_cmp(pl, r, &op, &a, &b)) return 0;
    if (op == OP_LT || op == OP_LE) {
        if (!simb_match_mag(pl, a, zx, zy) || !simb_reg_const(pl, b, r2)) return 0;
        *es_le = (op == OP_LE);
    } else {
        if (!simb_match_mag(pl, b, zx, zy) || !simb_reg_const(pl, a, r2)) return 0;
        *es_le = (op == OP_GE);
    }
    return isfinite(*r2) && *r2 > 0.0;
}

static int simb_match_sin(const SimbPlan *pl, int r, int *arg) {
    const SimbIns *in = simb_ins_de(pl, r);
    if (!in || in->op != OP_SIN) return 0;
    *arg = in->a;
    return 1;
}

// Argumento de un seno de la forma k * var (k constante, k = 1 si va desnudo).
static int simb_match_kvar(const SimbPlan *pl, int r, int var, double *k) {
    SimbProd p;
    if (!simb_prod(pl, r, &p)) return 0;
    int vistos = 0;
    for (int i = 0; i < p.n; i++) {
        if (p.reg[i] != var) return 0;
        vistos++;
    }
    if (vistos != 1) return 0;
    *k = p.coef;
    return 1;
}

// sin(k*tx) * sin(k*ty) con los dos senos en cualquier orden.
static int simb_match_prod_sin(const SimbPlan *pl, int r, int tx, int ty,
                               double *kx, double *ky) {
    SimbProd p;
    if (!simb_prod(pl, r, &p)) return 0;
    if (p.n != 2 || p.coef != 1.0) return 0;
    int arg[2];
    double k[2];
    for (int i = 0; i < 2; i++) {
        if (!simb_match_sin(pl, p.reg[i], &arg[i])) return 0;
        k[i] = 1.0;
    }
    int es_x[2] = {0, 0}, es_y[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
        if (simb_match_kvar(pl, arg[i], tx, &k[i])) es_x[i] = 1;
        else if (simb_match_kvar(pl, arg[i], ty, &k[i])) es_y[i] = 1;
        else return 0;
    }
    if (es_x[0] && es_y[1]) { *kx = k[0]; *ky = k[1]; return 1; }
    if (es_y[0] && es_x[1]) { *kx = k[1]; *ky = k[0]; return 1; }
    return 0;
}

// Condición de la trampa: sin(kx*tx) * sin(ky*ty) {>,>=} U.
static int simb_match_trap(const SimbPlan *pl, int r, int tx, int ty,
                           double *kx, double *ky, double *u, int *es_ge) {
    uint8_t op;
    int a, b;
    if (!simb_cmp(pl, r, &op, &a, &b)) return 0;
    double ka = 1.0, kb = 1.0;
    int prod_es_a;
    if (simb_match_prod_sin(pl, a, tx, ty, &ka, &kb)) {
        if (!simb_reg_const(pl, b, u)) return 0;
        prod_es_a = 1;
    } else if (simb_match_prod_sin(pl, b, tx, ty, &ka, &kb)) {
        if (!simb_reg_const(pl, a, u)) return 0;
        prod_es_a = 0;
    } else {
        return 0;
    }
    if (op == OP_LT || op == OP_LE) {
        if (prod_es_a) return 0;  // producto < U: no es la trampa buscada
        *es_ge = (op == OP_LE);
    } else {
        if (!prod_es_a) return 0;  // U > producto: no es la trampa buscada
        *es_ge = (op == OP_GE);
    }
    *kx = ka;
    *ky = kb;
    return isfinite(*kx) && isfinite(*ky) && *u > 0.0 && *u < 1.0;
}

// SEL(cond, const(esc), expr).
static int simb_match_sel(const SimbPlan *pl, int r, int *cond, double *esc, int *expr) {
    const SimbIns *in = simb_ins_de(pl, r);
    if (!in || in->op != SIMB_INS_SEL) return 0;
    if (!simb_reg_const(pl, in->b, esc)) return 0;
    *cond = in->a;
    *expr = in->c;
    return 1;
}

// SEL(cond, a, b) sin exigir constante en b: cond ? a : b.
static int simb_sel_partes(const SimbPlan *pl, int r, int *cond, int *a, int *b) {
    const SimbIns *in = simb_ins_de(pl, r);
    if (!in || in->op != SIMB_INS_SEL) return 0;
    *cond = in->a;
    *a = in->b;
    *b = in->c;
    return 1;
}

static void simb_quad_guardar(SimbPlan *pl, int modo2, int zx, int zy, int cx, int cy,
                              int s_n, int trap_en_zx, int cond_es_le, int trap_es_ge,
                              uint8_t abs_tx, uint8_t abs_ty, uint8_t abs_zy, double k_xy,
                              double r2, double kx, double ky, double u, double esc,
                              double dn) {
    SimbQuadTrig *q = &pl->quad;
    q->activo = 1;
    q->modo2 = modo2;
    q->s_cx = cx;
    q->s_cy = cy;
    q->s_zx = zx;
    q->s_zy = zy;
    q->s_n = s_n;
    q->cond_es_le = cond_es_le;
    q->trap_es_ge = trap_es_ge;
    q->trap_en_zx = trap_en_zx;
    q->abs_tx = abs_tx;
    q->abs_ty = abs_ty;
    q->abs_zy = abs_zy;
    q->k_xy = k_xy;
    q->r2 = r2;
    q->k_x = kx;
    q->k_y = ky;
    q->u = u;
    q->esc = esc;
    q->delta_n = dn;
}

static void simb_plan_detectar_quad_trig(SimbPlan *pl) {
    pl->quad.activo = 0;
    if (pl->n_slots != 5) return;

    int s_n = -1, n_cont = 0;
    for (int s = 0; s < 5; s++) {
        if (!pl->es_contador[s]) continue;
        n_cont++;
        s_n = s;
    }
    if (n_cont != 1) return;
    // Modo 1: escape al final del plan (cond_reg) y contador incondicional.
    // Modo 2: cond_reg == -1; escape y contador van en SEL anidados y el
    // contador solo avanza mientras no se ha escapado.
    int modo2 = pl->cond_reg < 0;
    if (modo2 ? pl->cont_cond[s_n] < 0 : pl->cont_cond[s_n] >= 0) return;

    int inv[2], ninv = 0, resto[2], nresto = 0;
    for (int s = 0; s < 5; s++) {
        if (s == s_n) continue;
        if (pl->out_reg[s] == s) {
            if (ninv < 2) inv[ninv++] = s;
        } else if (nresto < 2) {
            resto[nresto++] = s;
        }
    }
    if (ninv != 2 || nresto != 2) return;

    double dn = pl->delta_contador[s_n];
    if (!isfinite(dn) || dn == 0.0) return;

    for (int perm = 0; perm < 2; perm++) {
        int zx = resto[perm], zy = resto[1 - perm];
        for (int pinv = 0; pinv < 2; pinv++) {
            int cx = inv[pinv], cy = inv[1 - pinv];
            if (!modo2) {
                int rx = pl->out_reg[zx], ry = pl->out_reg[zy];
                int tc, expr, trap_en_zx;
                double esc;
                if (simb_match_sel(pl, rx, &tc, &esc, &expr)) trap_en_zx = 1;
                else if (simb_match_sel(pl, ry, &tc, &esc, &expr)) trap_en_zx = 0;
                else continue;
                int tx = trap_en_zx ? expr : rx;
                int ty = trap_en_zx ? ry : expr;
                uint8_t abs_tx = 0, abs_ty = 0, abs_zy = 0;
                double k_xy = 2.0;
                if (!simb_match_tx(pl, tx, zx, zy, cx, &abs_tx)) continue;
                if (!simb_match_ty(pl, ty, zx, zy, cy, &k_xy, &abs_ty, &abs_zy)) continue;
                double r2, kx, ky, u;
                int es_le, es_ge;
                if (!simb_match_escape(pl, pl->cond_reg, zx, zy, &r2, &es_le)) continue;
                if (!simb_match_trap(pl, tc, tx, ty, &kx, &ky, &u, &es_ge)) continue;
                if (!isfinite(esc)) continue;
                simb_quad_guardar(pl, 0, zx, zy, cx, cy, s_n, trap_en_zx, es_le, es_ge,
                                  abs_tx, abs_ty, abs_zy, k_xy,
                                  r2, kx, ky, u, esc, dn);
                return;
            }
            int ce = pl->cont_cond[s_n];
            for (int trap_en_zx = 1; trap_en_zx >= 0; trap_en_zx--) {
                int st_slot = trap_en_zx ? zx : zy;  // slot con la trampa
                int so_slot = trap_en_zx ? zy : zx;  // el otro slot
                int tc, ta, tb;
                if (!simb_sel_partes(pl, pl->out_reg[st_slot], &tc, &ta, &tb)) continue;
                double esc;
                if (!simb_reg_const(pl, ta, &esc) || !isfinite(esc)) continue;
                int oc, oa, ob;
                if (!simb_sel_partes(pl, pl->out_reg[so_slot], &oc, &oa, &ob)) continue;
                if (oc != ce || ob != so_slot) continue;
                int vc, va, vb;
                if (!simb_sel_partes(pl, tb, &vc, &va, &vb)) continue;
                if (vc != ce || vb != st_slot) continue;
                int tx, ty, x1, y1;
                if (trap_en_zx) {
                    tx = va;
                    ty = oa;
                    x1 = tb;
                    y1 = pl->out_reg[so_slot];
                } else {
                    tx = oa;
                    ty = va;
                    x1 = pl->out_reg[so_slot];
                    y1 = tb;
                }
                uint8_t abs_tx = 0, abs_ty = 0, abs_zy = 0;
                double k_xy = 2.0;
                if (!simb_match_tx(pl, tx, zx, zy, cx, &abs_tx)) continue;
                if (!simb_match_ty(pl, ty, zx, zy, cy, &k_xy, &abs_ty, &abs_zy)) continue;
                double r2, kx, ky, u;
                int es_le, es_ge;
                if (!simb_match_escape(pl, ce, zx, zy, &r2, &es_le)) continue;
                if (!simb_match_trap(pl, tc, x1, y1, &kx, &ky, &u, &es_ge)) continue;
                simb_quad_guardar(pl, 1, zx, zy, cx, cy, s_n, trap_en_zx, es_le, es_ge,
                                  abs_tx, abs_ty, abs_zy, k_xy,
                                  r2, kx, ky, u, esc, dn);
                return;
            }
        }
    }
}

// Bucle cuadrático puro: mismo patrón de 5 slots que el trigonométrico, pero sin
// trampa. Modo 1: escape final (cond_reg) y contador incondicional, con las
// salidas de zx/zy ya actualizadas. Modo 2: escape y contador dentro de SEL
// compartido, como el paso condicional de firmamento.
static void simb_plan_detectar_quad_puro(SimbPlan *pl) {
    pl->quad_puro.activo = 0;
    if (pl->n_slots != 5) return;

    int s_n = -1, n_cont = 0;
    for (int s = 0; s < 5; s++) {
        if (!pl->es_contador[s]) continue;
        n_cont++;
        s_n = s;
    }
    if (n_cont != 1) return;
    int modo2 = pl->cond_reg < 0;
    if (modo2 ? pl->cont_cond[s_n] < 0 : pl->cont_cond[s_n] >= 0) return;

    int inv[2], ninv = 0, resto[2], nresto = 0;
    for (int s = 0; s < 5; s++) {
        if (s == s_n) continue;
        if (pl->out_reg[s] == s) {
            if (ninv < 2) inv[ninv++] = s;
        } else if (nresto < 2) {
            resto[nresto++] = s;
        }
    }
    if (ninv != 2 || nresto != 2) return;

    double dn = pl->delta_contador[s_n];
    if (!isfinite(dn) || dn == 0.0) return;

    for (int perm = 0; perm < 2; perm++) {
        int zx = resto[perm], zy = resto[1 - perm];
        for (int pinv = 0; pinv < 2; pinv++) {
            int cx = inv[pinv], cy = inv[1 - pinv];
            int tx, ty, es_le;
            uint8_t abs_tx = 0, abs_ty = 0, abs_zy = 0;
            double k_xy = 2.0, r2;
            if (!modo2) {
                tx = pl->out_reg[zx];
                ty = pl->out_reg[zy];
                if (!simb_match_tx(pl, tx, zx, zy, cx, &abs_tx)) continue;
                if (!simb_match_ty(pl, ty, zx, zy, cy, &k_xy, &abs_ty, &abs_zy)) continue;
                if (!simb_match_escape(pl, pl->cond_reg, zx, zy, &r2, &es_le)) continue;
            } else {
                int ce = pl->cont_cond[s_n];
                int cond, a, b;
                if (!simb_sel_partes(pl, pl->out_reg[zx], &cond, &a, &b)) continue;
                if (cond != ce || b != zx) continue;
                tx = a;
                if (!simb_sel_partes(pl, pl->out_reg[zy], &cond, &a, &b)) continue;
                if (cond != ce || b != zy) continue;
                ty = a;
                if (!simb_match_tx(pl, tx, zx, zy, cx, &abs_tx)) continue;
                if (!simb_match_ty(pl, ty, zx, zy, cy, &k_xy, &abs_ty, &abs_zy)) continue;
                if (!simb_match_escape(pl, ce, zx, zy, &r2, &es_le)) continue;
            }
            SimbQuadPuro *q = &pl->quad_puro;
            q->activo = 1;
            q->modo2 = modo2;
            q->s_cx = cx;
            q->s_cy = cy;
            q->s_zx = zx;
            q->s_zy = zy;
            q->s_n = s_n;
            q->cond_es_le = es_le;
            q->abs_tx = abs_tx;
            q->abs_ty = abs_ty;
            q->abs_zy = abs_zy;
            q->k_xy = k_xy;
            q->r2 = r2;
            q->delta_n = dn;
            return;
        }
    }
}

static int construir_simb_plan(const Bloque *cuerpo, SimbPlan *pl) {
    memset(pl, 0, sizeof *pl);  // deja pl->quad.activo y quad_puro.activo = 0
    for (int s = 0; s < 16; s++) pl->cont_cond[s] = -1;
    if (!cuerpo || cuerpo->n < 1) return 0;

    SimbArena ar;
    int32_t vars[SIMB_PROF_ENT];
    SimbEstado st;
    int32_t cond = -1;

    // 1. Intento clásico: un único IT_IF al final (permite ruta nativa SSE2/NEON).
    int modo_clasico = 0;
    if (cuerpo->n >= 2 && cuerpo->items[cuerpo->n - 1].tipo == IT_IF &&
        cuerpo->items[cuerpo->n - 1].a) {
        simb_arena_init(&ar);
        st.d = SIMB_PROF_ENT;
        st.base = SIMB_PROF_ENT;
        for (int i = 0; i < SIMB_PROF_ENT; i++) {
            vars[i] = simb_interna(&ar, (SimbNodo){SN_VAR, 0, i, 0, 0, 0});
            st.pila[i] = vars[i];
        }
        if (simb_ejecutar_items(&ar, cuerpo->items, cuerpo->n - 1, &st) &&
            st.d == SIMB_PROF_ENT + 1) {
            int pura = 1;
            for (int i = 0; i < SIMB_PROF_ENT; i++)
                if (st.pila[i] != vars[i]) { pura = 0; break; }
            if (pura) {
                int32_t c_tmp = st.pila[--st.d];
                if (simb_ejecutar_items(&ar, cuerpo->items[cuerpo->n - 1].a->items,
                                        cuerpo->items[cuerpo->n - 1].a->n, &st) &&
                    st.d == SIMB_PROF_ENT) {
                    cond = c_tmp;
                    modo_clasico = 1;
                }
            }
        }
    }

    // 2. Respaldo general: ejecuta el cuerpo completo (múltiples if/ifelse, sin/cos, etc.).
    if (!modo_clasico) {
        simb_arena_init(&ar);
        st.d = SIMB_PROF_ENT;
        st.base = SIMB_PROF_ENT;
        for (int i = 0; i < SIMB_PROF_ENT; i++) {
            vars[i] = simb_interna(&ar, (SimbNodo){SN_VAR, 0, i, 0, 0, 0});
            st.pila[i] = vars[i];
        }
        if (!simb_ejecutar_items(&ar, cuerpo->items, cuerpo->n, &st)) return 0;
        if (st.d != SIMB_PROF_ENT) return 0;
        cond = -1;
    }

    uint32_t mask_cond = 0;
    if (cond >= 0 && !simb_node_marca_vars(&ar, cond, &mask_cond)) return 0;
    uint32_t mask_out[SIMB_PROF_ENT];
    uint32_t mask_todo = mask_cond;
    int min_var = SIMB_PROF_ENT;
    for (int i = 0; i < SIMB_PROF_ENT; i++) {
        mask_out[i] = 0;
        if (st.pila[i] != vars[i]) {
            if (!simb_node_marca_vars(&ar, st.pila[i], &mask_out[i])) return 0;
            mask_todo |= mask_out[i];
            if (i < min_var) min_var = i;
        }
    }
    for (int i = 0; i < SIMB_PROF_ENT; i++) {
        if ((mask_todo & (1u << i)) && i < min_var) min_var = i;
    }
    if (min_var >= SIMB_PROF_ENT) return 0;
    int n_slots = SIMB_PROF_ENT - min_var;
    if (n_slots <= 0 || n_slots > SIMB_PROF_ENT) return 0;
    pl->n_slots = n_slots;

    // Detecta contadores (incondicionales o sel(cond, v+delta, v)) no leídos por otros slots.
    int32_t cont_cond_node[16];
    for (int s = 0; s < 16; s++) cont_cond_node[s] = -1;
    for (int i = min_var; i < SIMB_PROF_ENT; i++) {
        int s = i - min_var;
        int32_t out_id = st.pila[i];
        if (out_id == vars[i]) continue;
        double delta = 0.0;
        int32_t cc = -1;
        if (simb_es_contador_node(&ar, out_id, vars[i], &delta, &cc) &&
            !(mask_cond & (1u << i))) {
            int usado_otro = 0;
            for (int j = min_var; j < SIMB_PROF_ENT; j++) {
                if (j != i && (mask_out[j] & (1u << i))) { usado_otro = 1; break; }
            }
            if (!usado_otro) {
                pl->es_contador[s] = 1;
                pl->delta_contador[s] = delta;
                cont_cond_node[s] = cc;
                continue;
            }
        }
        pl->estado_idx[pl->n_estado++] = s;
    }
    if (pl->n_estado == 0) return 0;

    int mapa[SIMB_NODOS_MAX];
    for (int i = 0; i < ar.n_nodos; i++) mapa[i] = -1;
    if (cond >= 0) {
        int cr = simb_emitir_nodo(&ar, cond, min_var, mapa, pl);
        if (cr < 0) return 0;
        pl->cond_reg = cr;
    } else {
        pl->cond_reg = -1;
    }
    for (int i = min_var; i < SIMB_PROF_ENT; i++) {
        int s = i - min_var;
        int rr = simb_emitir_nodo(&ar, st.pila[i], min_var, mapa, pl);
        if (rr < 0) return 0;
        pl->out_reg[s] = rr;
        if (pl->es_contador[s] && cont_cond_node[s] >= 0) {
            int cr = simb_emitir_nodo(&ar, cont_cond_node[s], min_var, mapa, pl);
            if (cr < 0) return 0;
            pl->cont_cond[s] = cr;
        }
    }
    simb_plan_detectar_quad_trig(pl);
    if (!pl->quad.activo) simb_plan_detectar_quad_puro(pl);
    return 1;
}

// Seno y coseno en grados con reducción de cuadrante y polinomio de Horner
// sobre [-pi/4, pi/4] (error < 1e-15, mucho más rápido que libm en bucles).
static inline double sin_deg_rapido(double deg) {
    double q = deg * (1.0 / 90.0);
    if (!(q > -1e9 && q < 1e9)) return sin(deg * (JIT_PI / 180.0));
    // Redondeo al entero más cercano y cuadrante exacto en complemento a dos:
    // para ki < 0, ki & 3 sigue dando el cuadrante correcto.
    int64_t ki = (int64_t)(q >= 0.0 ? q + 0.5 : q - 0.5);
    double t = (q - (double)ki) * (JIT_PI * 0.5);
    double t2 = t * t;
    int q4 = (int)(ki & 3);
    if (q4 & 1) {
        double p = 1.0 + t2 * (-1.0 / 2.0 + t2 * (1.0 / 24.0 +
                   t2 * (-1.0 / 720.0 + t2 * (1.0 / 40320.0 +
                   t2 * (-1.0 / 3628800.0 + t2 * (1.0 / 479001600.0 +
                   t2 * (-1.0 / 87178291200.0)))))));
        return q4 == 1 ? p : -p;
    } else {
        double p = t * (1.0 + t2 * (-1.0 / 6.0 + t2 * (1.0 / 120.0 +
                   t2 * (-1.0 / 5040.0 + t2 * (1.0 / 362880.0 +
                   t2 * (-1.0 / 39916800.0 + t2 * (1.0 / 6227020800.0 +
                   t2 * (-1.0 / 1307674368000.0))))))));
        return q4 == 0 ? p : -p;
    }
}

static inline double cos_deg_rapido(double deg) {
    return sin_deg_rapido(deg + 90.0);
}

// Coseno de pi/2 * frac con el polinomio de grado 12 de sin_deg_rapido para
// cuadrantes impares (|frac| <= 1/2). Sirve para comparar productos de senos
// sin reducir cada ángulo por separado.
static inline double cos_cuad_rapido(double frac) {
    double t = frac * (JIT_PI * 0.5);
    double t2 = t * t;
    return 1.0 + t2 * (-1.0 / 2.0 + t2 * (1.0 / 24.0 +
           t2 * (-1.0 / 720.0 + t2 * (1.0 / 40320.0 +
           t2 * (-1.0 / 3628800.0 + t2 * (1.0 / 479001600.0 +
           t2 * (-1.0 / 87178291200.0)))))));
}

static inline uint64_t dbl_bits(double v) {
    uint64_t b;
    memcpy(&b, &v, sizeof b);
    return b;
}

static int64_t ejecutar_simb_plan(const SimbPlan *pl, double *pila, int64_t sp, int reps) {
    int ns = pl->n_slots;
    if (sp < ns) return -1;
    double *base = pila + sp - ns;

    // Bucle cuadrático con trampa trigonométrica reconocido en el grafo: se
    // evalúa en variables locales, con el seno de ty solo cuando el de tx no
    // puede alcanzar el umbral, punto fijo exacto y detección de ciclo de Brent.
    if (pl->quad.activo) {
        const SimbQuadTrig *q = &pl->quad;
        double cx = base[q->s_cx], cy = base[q->s_cy];
        double zx = base[q->s_zx], zy = base[q->s_zy];
        double n = base[q->s_n];
        const double dn = q->delta_n;
        const double r2 = q->r2;
        const double kx = q->k_x, ky = q->k_y;
        // kx/90 y ky/90 fijos: una multiplicación por iteración en vez de dos.
        const double kx_90 = kx * (1.0 / 90.0);
        const double ky_90 = ky * (1.0 / 90.0);
        const double esc = q->esc;
        const double u = q->u;
        // Margen de redondeo: |sin| <= 1 + eps, así que por debajo de u - 1e-12
        // el producto no puede alcanzar u pase lo que pase con el otro seno.
        const double u_chk = u - 1e-12;
        uint64_t snap_x = dbl_bits(zx), snap_y = dbl_bits(zy);
        // Bits del estado actual: se mantienen junto a zx/zy en vez de
        // recomputarlos en cada pasada (el estado cambia una sola vez por paso).
        uint64_t zxb = snap_x, zyb = snap_y;
        double snap_n = n;
        int snap_len = 1, snap_step = 0, ciclo_hallado = 0, iter = 0;
        // Si u_chk > 0.707, los dos senos del producto tienen que superar ese
        // valor en módulo: solo ocurre en cuadrantes impares y a menos de
        // acos(u_chk) del máximo. max_frac lo mide en fracciones de 90 grados.
        const int filtro_cuad = (u_chk > 0.707107 && u_chk < 1.0);
        const double max_frac = filtro_cuad ? (acos(u_chk) * (2.0 / JIT_PI) + 1e-9) : 1.0;
        while (iter < reps) {
            double zx2 = zx * zx, zy2 = zy * zy, mag = zx2 + zy2;
            int dentro = 1;
            if (q->modo2) {
                // Escape dentro de los slots: fuera de él los valores ya no iteran.
                dentro = q->cond_es_le ? (mag <= r2) : (mag < r2);
            } else if (q->cond_es_le ? !(mag <= r2) : !(mag < r2)) {
                break;
            }
            double tx, ty;
            if (dentro) {
                double dx = zx2 - zy2;
                if (q->abs_tx) dx = fabs(dx);
                tx = dx + cx;
                double zy_e = q->abs_zy ? fabs(zy) : zy;
                double p = (zx * zy_e) * q->k_xy;
                if (q->abs_ty) p = fabs(p);
                ty = p + cy;
                n += dn;
            } else {
                tx = zx;
                ty = zy;
            }
            int trampa = 0;
            int resuelto = 0;
            if (filtro_cuad) {
                // Filtro exacto de cuadrante y signo: si frac no está cerca del
                // máximo, o los cuadrantes no son impares del mismo signo, el
                // producto no puede alcanzar u y la trampa es 0 sin más.
                double qx = tx * kx_90;
                if (qx > -1e9 && qx < 1e9) {
                    int64_t kix = (int64_t)(qx >= 0.0 ? qx + 0.5 : qx - 0.5);
                    double fx = qx - (double)kix;
                    if (!((kix & 1) && fabs(fx) <= max_frac)) {
                        resuelto = 1;
                    } else {
                        double qy = ty * ky_90;
                        if (qy > -1e9 && qy < 1e9) {
                            int64_t kiy = (int64_t)(qy >= 0.0 ? qy + 0.5 : qy - 0.5);
                            double fy = qy - (double)kiy;
                            resuelto = 1;
                            if (((kix ^ kiy) & 3) == 0 && fabs(fy) <= max_frac) {
                                double prod = cos_cuad_rapido(fx) * cos_cuad_rapido(fy);
                                trampa = q->trap_es_ge ? (prod >= u) : (prod > u);
                            }
                        }
                    }
                }
            }
            if (!resuelto) {
                double sa = sin_deg_rapido(kx * tx);
                if (fabs(sa) > u_chk) {
                    double sb = sin_deg_rapido(ky * ty);
                    double prod = sa * sb;
                    trampa = q->trap_es_ge ? (prod >= u) : (prod > u);
                }
            }
            if (trampa) {
                if (q->trap_en_zx) tx = esc;
                else ty = esc;
            }
            iter++;
            uint64_t txb = dbl_bits(tx), tyb = dbl_bits(ty);
            if (txb == zxb && tyb == zyb) {
                // Punto fijo: dentro solo queda avanzar el contador; fuera ya
                // no cambia nada y se sale sin tocar n.
                if (dentro) {
                    n += (double)(reps - iter) * dn;
                    zx = tx;
                    zy = ty;
                }
                break;
            }
            zx = tx;
            zy = ty;
            zxb = txb;
            zyb = tyb;
            if (!ciclo_hallado && iter < reps) {
                if (txb == snap_x && tyb == snap_y) {
                    int periodo = snap_step + 1;
                    int restantes = reps - iter;
                    int vueltas = restantes / periodo;
                    if (vueltas > 0) {
                        n += (double)vueltas * (n - snap_n);
                        iter += vueltas * periodo;
                    }
                    ciclo_hallado = 1;
                } else if (++snap_step >= snap_len) {
                    snap_x = txb;
                    snap_y = tyb;
                    snap_n = n;
                    snap_step = 0;
                    if (snap_len < 1024) snap_len <<= 1;
                }
            }
        }
        base[q->s_cx] = cx;
        base[q->s_cy] = cy;
        base[q->s_zx] = zx;
        base[q->s_zy] = zy;
        base[q->s_n] = n;
        return sp;
    }

    // Bucle cuadrático puro: mismo esqueleto que el trigonométrico sin trampa.
    // Punto fijo exacto y detección de ciclo de Brent para cerrar órbitas
    // periódicas (bulbos) en lugar de agotar todas las repeticiones.
    if (pl->quad_puro.activo) {
        const SimbQuadPuro *q = &pl->quad_puro;
        double cx = base[q->s_cx], cy = base[q->s_cy];
        double zx = base[q->s_zx], zy = base[q->s_zy];
        double n = base[q->s_n];
        const double dn = q->delta_n;
        const double r2 = q->r2;
        // Cardioide principal y bulbo de periodo 2 de Mandelbrot puro: solo si
        // zx y zy se descartan después (z_muerto), se arranca en (0, 0), n == 0,
        // R2 == 4 y dn == 1. El margen evita saltar puntos de frontera.
        if (q->z_muerto && q->k_xy == 2.0 && !q->abs_tx && !q->abs_ty && !q->abs_zy &&
            zx == 0.0 && zy == 0.0 && n == 0.0 && r2 == 4.0 &&
            dn == 1.0 && reps > 0) {
            const double xm = cx - 0.25;
            const double cy2 = cy * cy;
            const double qc = xm * xm + cy2;
            const double rhs_c = 0.25 * cy2;
            const double xp = cx + 1.0;
            if (qc * (qc + xm) < rhs_c - 1e-12 * (1.0 + rhs_c) ||
                xp * xp + cy2 < 0.0625 - 1e-12) {
                base[q->s_n] = (double)reps;
                return sp;
            }
        }
        uint64_t snap_x = dbl_bits(zx), snap_y = dbl_bits(zy);
        uint64_t zxb = snap_x, zyb = snap_y;
        double snap_n = n;
        int snap_len = 1, snap_step = 0, ciclo_hallado = 0, iter = 0;
        while (iter < reps) {
            double zx2 = zx * zx, zy2 = zy * zy, mag = zx2 + zy2;
            int dentro = q->cond_es_le ? (mag <= r2) : (mag < r2);
            // En modo 2 la salida y el contador van dentro de SEL: fuera de la
            // condición nada cambia, igual que en el intérprete.
            if (!dentro) break;
            double dx = zx2 - zy2;
            if (q->abs_tx) dx = fabs(dx);
            double tx = dx + cx;
            double zy_e = q->abs_zy ? fabs(zy) : zy;
            double p = (zx * zy_e) * q->k_xy;
            if (q->abs_ty) p = fabs(p);
            double ty = p + cy;
            n += dn;
            iter++;
            uint64_t txb = dbl_bits(tx), tyb = dbl_bits(ty);
            if (txb == zxb && tyb == zyb) {
                // Punto fijo: dentro solo queda avanzar el contador.
                n += (double)(reps - iter) * dn;
                zx = tx;
                zy = ty;
                break;
            }
            zx = tx;
            zy = ty;
            zxb = txb;
            zyb = tyb;
            if (!ciclo_hallado && iter < reps) {
                if (txb == snap_x && tyb == snap_y) {
                    int periodo = snap_step + 1;
                    int restantes = reps - iter;
                    int vueltas = restantes / periodo;
                    if (vueltas > 0) {
                        n += (double)vueltas * (n - snap_n);
                        iter += vueltas * periodo;
                    }
                    ciclo_hallado = 1;
                } else if (++snap_step >= snap_len) {
                    snap_x = txb;
                    snap_y = tyb;
                    snap_n = n;
                    snap_step = 0;
                    if (snap_len < 1024) snap_len <<= 1;
                }
            }
        }
        base[q->s_cx] = cx;
        base[q->s_cy] = cy;
        base[q->s_zx] = zx;
        base[q->s_zy] = zy;
        base[q->s_n] = n;
        return sp;
    }

    double reg[SIMB_PLAN_MAX];
    for (int s = 0; s < ns; s++) reg[s] = base[s];

    int ne = pl->n_estado;
    uint64_t snap[16];
    double snap_c[16];
    for (int k = 0; k < ne; k++) memcpy(&snap[k], &reg[pl->estado_idx[k]], 8);
    for (int s = 0; s < ns; s++) snap_c[s] = reg[s];
    int snap_len = 1, snap_step = 0;
    int n_ins = pl->n_ins;
    const SimbIns *ins = pl->ins;
    int ciclo_hallado = 0;
    int iter = 0;

    while (iter < reps) {
        for (int i = 0; i < n_ins; i++) {
            const SimbIns *in = &ins[i];
            double v;
            switch (in->op) {
            case SIMB_INS_CONST: v = in->val; break;
            case SIMB_INS_SEL: {
                double cv_sel = reg[in->a];
                v = (cv_sel != 0.0 && cv_sel == cv_sel) ? reg[in->b] : reg[in->c];
                break;
            }
            case OP_NEG: v = -reg[in->a]; break;
            case OP_ABS: v = fabs(reg[in->a]); break;
            case OP_SIN: v = sin_deg_rapido(reg[in->a]); break;
            case OP_COS: v = cos_deg_rapido(reg[in->a]); break;
            case OP_SQRT: v = reg[in->a] >= 0.0 ? sqrt(reg[in->a]) : NAN; break;
            case OP_ADD: v = reg[in->a] + reg[in->b]; break;
            case OP_SUB: v = reg[in->a] - reg[in->b]; break;
            case OP_MUL: v = reg[in->a] * reg[in->b]; break;
            case OP_DIV: v = reg[in->a] / reg[in->b]; break;
            case OP_LT: v = reg[in->a] < reg[in->b] ? 1.0 : 0.0; break;
            case OP_LE: v = reg[in->a] <= reg[in->b] ? 1.0 : 0.0; break;
            case OP_GT: v = reg[in->a] > reg[in->b] ? 1.0 : 0.0; break;
            case OP_GE: v = reg[in->a] >= reg[in->b] ? 1.0 : 0.0; break;
            case OP_EQ: v = reg[in->a] == reg[in->b] ? 1.0 : 0.0; break;
            case OP_NE: v = reg[in->a] != reg[in->b] ? 1.0 : 0.0; break;
            default: return -1;
            }
            reg[ns + i] = v;
        }
        if (pl->cond_reg >= 0) {
            double cv = reg[pl->cond_reg];
            if (cv == 0.0 || cv != cv) break;
        }
        double nxt[16];
        for (int s = 0; s < ns; s++) nxt[s] = reg[pl->out_reg[s]];
        int todo_igual = 1;
        for (int s = 0; s < ns; s++) {
            uint64_t a_b, b_b;
            memcpy(&a_b, &reg[s], 8);
            memcpy(&b_b, &nxt[s], 8);
            if (a_b != b_b) { todo_igual = 0; break; }
        }
        for (int s = 0; s < ns; s++) reg[s] = nxt[s];
        iter++;
        // Punto fijo exacto de una función pura: ningún slot cambió -> fin.
        if (todo_igual) break;
        if (!ciclo_hallado && iter < reps) {
            int igual = 1;
            for (int k = 0; k < ne; k++) {
                uint64_t b;
                memcpy(&b, &reg[pl->estado_idx[k]], 8);
                if (b != snap[k]) { igual = 0; break; }
            }
            if (igual) {
                int periodo = snap_step + 1;
                int restantes = reps - iter;
                int vueltas = restantes / periodo;
                if (vueltas > 0) {
                    // Incremento exacto de cada contador en todo el ciclo (funciona
                    // tanto para contadores incondicionales como condicionales).
                    for (int s = 0; s < ns; s++) {
                        if (pl->es_contador[s]) {
                            double dc = (pl->cont_cond[s] < 0)
                                            ? (double)periodo * pl->delta_contador[s]
                                            : (reg[s] - snap_c[s]);
                            reg[s] += (double)vueltas * dc;
                        }
                    }
                    iter += vueltas * periodo;
                }
                ciclo_hallado = 1;
            } else if (++snap_step >= snap_len) {
                for (int k = 0; k < ne; k++) memcpy(&snap[k], &reg[pl->estado_idx[k]], 8);
                for (int s = 0; s < ns; s++) snap_c[s] = reg[s];
                snap_step = 0;
                if (snap_len < 1024) snap_len <<= 1;
            }
        }
    }
    for (int s = 0; s < ns; s++) base[s] = reg[s];
    return sp;
}

// Longitud del tramo que empieza en `ini` y termina en el n_if-ésimo IT_IF
// (cada IT_IF a lo sumo JIT_MAX_PERIODO ítems del anterior), o 0 si no está.
static int tramo_hasta_ifs(const Bloque *b, int ini, int n_if) {
    int pos = ini;
    for (int v = 0; v < n_if; v++) {
        int fin = pos;
        while (fin < b->n && fin - pos < JIT_MAX_PERIODO && b->items[fin].tipo != IT_IF)
            fin++;
        if (fin >= b->n || b->items[fin].tipo != IT_IF) return 0;
        pos = fin + 1;
    }
    return pos - ini;
}

static void detectar_bucles_simbolicos(Bloque *b) {
    if (!b || b->n < JIT_MIN_REPETICIONES) return;
    int lee = 0, escribe = 0;
    int fallos_paso1 = 0;
    while (lee < b->n) {
        int largo1 = tramo_hasta_ifs(b, lee, 1);
        int plegado = 0;
        // Primero tramos de 1 IT_IF (rápido y como antes); si no alcanza el
        // mínimo, tramos de 2 IT_IF consecutivos (Modo 2: paso + trampa).
        for (int n_if = 1; n_if <= 2 && !plegado; n_if++) {
            int largo0 = n_if == 1 ? largo1 : tramo_hasta_ifs(b, lee, n_if);
            if (!largo0) continue;
            SimbFirma base;
            simb_calcular_firma(b->items + lee, largo0, &base);
            if (!base.valida) continue;
            int k = 1;
            int cur = lee + largo0;
            int ult_ini = lee;
            while (cur < b->n) {
                int largo = tramo_hasta_ifs(b, cur, n_if);
                if (!largo) break;
                SimbFirma sig;
                simb_calcular_firma(b->items + cur, largo, &sig);
                if (!sig.valida || sig.hash != base.hash) break;
                k++;
                ult_ini = cur;
                cur += largo;
            }
            // El tramo de 1 IT_IF que sigue a una fase de 1 IF puede tener la
            // misma firma y colarse como última repetición, robándole el primer
            // paso a la fase siguiente. Si los dos tramos de 2 IT_IF que vienen
            // detrás coinciden entre sí, es una fase nueva: devuelve el último.
            if (n_if == 1 && k > JIT_MIN_REPETICIONES) {
                int l2a = tramo_hasta_ifs(b, ult_ini, 2);
                int l2b = l2a ? tramo_hasta_ifs(b, ult_ini + l2a, 2) : 0;
                if (l2a && l2b) {
                    SimbFirma s2a, s2b;
                    simb_calcular_firma(b->items + ult_ini, l2a, &s2a);
                    simb_calcular_firma(b->items + ult_ini + l2a, l2b, &s2b);
                    if (s2a.valida && s2b.valida && s2a.hash == s2b.hash) {
                        cur = ult_ini;
                        k--;
                    }
                }
            }
            if (k < JIT_MIN_REPETICIONES) continue;
            Bloque *cuerpo = bloque_nuevo();
            if (cuerpo) {
                for (int i = 0; i < largo0; i++) {
                    if (bloque_anade_simple(cuerpo, b->items[lee + i])) {
                        bloque_libre(cuerpo);
                        cuerpo = NULL;
                        break;
                    }
                }
            }
            if (!cuerpo) continue;
            for (int i = lee + largo0; i < cur; i++) {
                bloque_libre(b->items[i].a);
                bloque_libre(b->items[i].b);
                b->items[i].a = NULL;
                b->items[i].b = NULL;
            }
            Item it;
            memset(&it, 0, sizeof it);
            it.tipo = IT_BUCLE;
            it.salida_temprana = base.pura_cond ? 1 : 0;
            it.a = cuerpo;
            it.repeticiones = k;
            b->items[escribe++] = it;
            lee = cur;
            plegado = 1;
        }
        if (plegado) {
            fallos_paso1 = 0;
            continue;
        }
        // Sin bucle: avanza un solo ítem las primeras veces para no saltar el
        // inicio de una fase tras un prefijo (0 0 0 ...); después, el tramo del
        // primer IT_IF para mantener el coste lineal en shaders sin bucles.
        int avanza;
        if (fallos_paso1 < 64) {
            avanza = 1;
            fallos_paso1++;
        } else {
            avanza = largo1 ? largo1 : 1;
        }
        for (int i = 0; i < avanza; i++) b->items[escribe++] = b->items[lee++];
    }
    b->n = escribe;
}

static void detectar_bucles(Bloque *b) {
    detectar_bucles_simbolicos(b);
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
            // Las repeticiones 2..k son iguales en estructura, pero no comparten
            // memoria con la primera (cada una tiene sus propios subbloques): los
            // del primer periodo viven ahora en cuerpo, y los demás se sueltan.
            for (int i = mejor_l; i < mejor_l * mejor_k; i++) {
                bloque_libre(b->items[lee + i].a);
                bloque_libre(b->items[lee + i].b);
                b->items[lee + i].a = NULL;
                b->items[lee + i].b = NULL;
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
    int posicion[JIT_SOMBRA_MAX];  // posición absoluta que guarda cada ranura
    int conocida[JIT_SOMBRA_MAX];
    double valor[JIT_SOMBRA_MAX];
} Sombra;

static int sombra_slot(int r) { return ((r % JIT_SOMBRA_MAX) + JIT_SOMBRA_MAX) % JIT_SOMBRA_MAX; }

static void sombra_poner(Sombra *s, int r, int conocida, double valor) {
    if (r < 0) return;
    int k = sombra_slot(r);
    s->posicion[k] = r;
    s->conocida[k] = conocida;
    s->valor[k] = valor;
}

static int sombra_leer(const Sombra *s, int r, double *valor) {
    if (r < 0 || r >= s->d || r < s->d - JIT_SOMBRA_MAX) return 0;
    int k = sombra_slot(r);
    if (s->posicion[k] != r || !s->conocida[k]) return 0;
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

// Exige la misma profundidad (mismas ranuras) y deja como conocidos solo los
// valores en los que las dos ramas coinciden. La profundidad máxima y mínima se
// quedan con la peor de las dos: el guardián de entrada del código nativo usa ese
// máximo.
static int sombra_mezclar(Sombra *a, const Sombra *b) {
    if (a->d != b->d) return 0;
    if (b->maximo > a->maximo) a->maximo = b->maximo;
    if (b->minimo < a->minimo) a->minimo = b->minimo;
    int desde = a->d - JIT_SOMBRA_MAX;
    if (desde < 0) desde = 0;
    for (int r = desde; r < a->d; r++) {
        double va = 0, vb = 0;
        int ka = sombra_leer(a, r, &va);
        int kb = sombra_leer(b, r, &vb);
        if (!ka || !kb || memcmp(&va, &vb, sizeof va) != 0) sombra_poner(a, r, 0, 0);
    }
    return 1;
}

static int sombra_entero(const Sombra *s, int r, int64_t *v) {
    double x;
    if (!sombra_leer(s, r, &x)) return 0;
    if (!(x >= -9.0e18 && x <= 9.0e18)) return 0;  // también descarta NaN
    if (x != floor(x)) return 0;
    *v = (int64_t)x;
    return 1;
}

static void sombra_copy(Sombra *s, int64_t n) {
    if (n <= 0) return;
    if (n > JIT_SOMBRA_MAX / 2) {
        for (int64_t i = 0; i < n; i++) sombra_empujar(s, 0, 0);
        return;
    }
    int kk[JIT_SOMBRA_MAX];
    double vv[JIT_SOMBRA_MAX];
    for (int i = 0; i < (int)n; i++) {
        vv[i] = 0;
        kk[i] = sombra_leer(s, s->d - (int)n + i, &vv[i]);
    }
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
    for (int i = 0; i < cuantos; i++) {
        vv[i] = 0;
        kk[i] = sombra_leer(s, desde + i, &vv[i]);
    }
    int64_t base = (int64_t)s->d - n;  // primera ranura de la ventana que gira
    for (int r = desde; r < s->d; r++) sombra_poner(s, r, 0, 0);
    for (int i = 0; i < cuantos; i++) {
        // i cuenta desde `desde`, que con n > JIT_SOMBRA_MAX no es el principio
        // de la ventana: hay que volver al desplazamiento real dentro de ella
        // antes de girar.
        int64_t o = (int64_t)(desde + i) - base;
        int64_t destino = base + ((o + j) % n + n) % n;
        if (destino >= desde && destino < s->d) sombra_poner(s, (int)destino, kk[i], vv[i]);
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
        double v = 0;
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
        double v = 0;
        int k = sombra_leer(s, s->d - 1 - (int)n, &v);
        sombra_empujar(s, k, v);
        return 1;
    }
    case OP_ROLL: {
        int64_t n, j;
        // PostScript dice `n j roll` y j se apila al final: arriba está j.
        if (!sombra_entero(s, s->d - 1, &j)) return 0;
        if (!sombra_entero(s, s->d - 2, &n) || n < 0 || n > JIT_PILA_MAX) return 0;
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
            if (!sombra_mezclar(s, &rama)) return 0;
            break;
        }
        case IT_IFELSE: {
            sombra_sacar(s);
            Sombra si = *s, no = *s;
            if (!sombra_bloque(it->a, &si)) return 0;
            if (!sombra_bloque(it->b, &no)) return 0;
            if (!sombra_mezclar(&si, &no)) return 0;
            *s = si;
            break;
        }
        case IT_BUCLE: {
            Sombra antes = *s;
            if (!sombra_bloque(it->a, s)) return 0;
            if (s->d == antes.d) {
                // Punto fijo de los conocidos: con k repeticiones no basta con
                // que un valor coincida al principio y al final de UNA
                // iteración. Se itera hasta que el conjunto no cambie (solo
                // puede encoger, así que termina).
                int maximo = s->maximo, minimo = s->minimo;
                Sombra x = antes;
                for (;;) {
                    Sombra t = x;
                    if (!sombra_bloque(it->a, &t)) return 0;
                    Sombra siguiente = x;
                    if (!sombra_mezclar(&siguiente, &t)) return 0;
                    int cambio = 0;
                    int desde = x.d - JIT_SOMBRA_MAX;
                    if (desde < 0) desde = 0;
                    for (int r = desde; r < x.d && !cambio; r++) {
                        double a = 0, b = 0;
                        int ka = sombra_leer(&x, r, &a);
                        int kb = sombra_leer(&siguiente, r, &b);
                        if (ka != kb || (ka && memcmp(&a, &b, sizeof a) != 0)) cambio = 1;
                    }
                    x = siguiente;
                    if (!cambio) break;
                }
                *s = x;
                s->maximo = maximo;
                s->minimo = minimo;
            } else {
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
// Los que el PLRM puede rechazar (división por cero, dominio, desplazamiento
// fuera de rango) señalan el error devolviendo NaN: los dos caminos lo
// comprueban y fallan igual.

#ifdef JIT_INTERPRETE

// Convierte a entero solo si el valor es un número finito que cabe en int64.
static int valor_entero(double v, int64_t *r) {
    if (!(v >= -9.0e18 && v <= 9.0e18)) return 0;  // también descarta NaN
    *r = (int64_t)v;
    return 1;
}

// div: undefinedresult si el divisor es cero.
static double ay_div(double a, double b) { return b == 0.0 ? NAN : a / b; }

// sqrt: rangecheck si el operando es negativo.
static double ay_sqrt(double a) { return a < 0.0 ? NAN : sqrt(a); }

// idiv y mod: undefinedresult si el divisor es cero.
static double ay_idiv(double a, double b) {
    int64_t x, y;
    if (!valor_entero(a, &x) || !valor_entero(b, &y)) return 0.0;
    if (y == 0) return NAN;
    if (x == INT64_MIN && y == -1) return (double)x;
    return (double)(x / y);
}

static double ay_mod(double a, double b) {
    int64_t x, y;
    if (!valor_entero(a, &x) || !valor_entero(b, &y)) return 0.0;
    if (y == 0) return NAN;
    if (x == INT64_MIN && y == -1) return 0.0;
    return (double)(x % y);
}

// bitshift: rangecheck si el desplazamiento no cabe en un entero de 64 bits.
static double ay_bitshift(double a, double b) {
    int64_t x, s;
    if (!valor_entero(a, &x) || !valor_entero(b, &s)) return 0.0;
    if (s > 63 || s < -63) return NAN;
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
static double ay_atan(double a, double b) {
    double r = atan2(a, b) * (180.0 / JIT_PI);
    if (r < 0.0) r += 360.0;
    if (r >= 360.0) r = 0.0;
    return r;
}
static double ay_exp(double a, double b) { return pow(a, b); }
// ln y log: rangecheck si el operando no es positivo.
static double ay_ln(double a) { return a > 0.0 ? log(a) : NAN; }
static double ay_log(double a) { return a > 0.0 ? log10(a) : NAN; }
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
    // PostScript dice `n j roll` y j se apila al final: arriba está j y debajo n.
    if (!valor_entero(pila[m - 1], &j) || !valor_entero(pila[m - 2], &n) || n < 0 || n > m - 2) return -1;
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

// Operaciones que el PLRM puede rechazar (división por cero, dominio de
// sqrt/ln/log, desplazamiento fuera de rango): el ayudante señala el error con
// NaN y aquí se convierte en -1.
static int ejecutar_estricta(uint8_t op, double *pila, int *prof) {
    int p = *prof;
    double r = 0;
    switch (op) {
    case OP_DIV: if (p < 2) return -1; r = ay_div(pila[p - 2], pila[p - 1]); p--; break;
    case OP_IDIV: if (p < 2) return -1; r = ay_idiv(pila[p - 2], pila[p - 1]); p--; break;
    case OP_MOD: if (p < 2) return -1; r = ay_mod(pila[p - 2], pila[p - 1]); p--; break;
    case OP_BITSHIFT: if (p < 2) return -1; r = ay_bitshift(pila[p - 2], pila[p - 1]); p--; break;
    case OP_SQRT: if (p < 1) return -1; r = ay_sqrt(pila[p - 1]); break;
    case OP_LN: if (p < 1) return -1; r = ay_ln(pila[p - 1]); break;
    case OP_LOG: if (p < 1) return -1; r = ay_log(pila[p - 1]); break;
    default: return -1;
    }
    if (isnan(r)) return -1;
    pila[p - 1] = r;
    *prof = p;
    return 0;
}

static int ejecutar_op(uint8_t op, double *pila, int *prof) {
    int p = *prof;
    switch (op) {
    case OP_ADD: if (p < 2) return -1; pila[p - 2] = pila[p - 2] + pila[p - 1]; p--; break;
    case OP_SUB: if (p < 2) return -1; pila[p - 2] = pila[p - 2] - pila[p - 1]; p--; break;
    case OP_MUL: if (p < 2) return -1; pila[p - 2] = pila[p - 2] * pila[p - 1]; p--; break;
    case OP_DIV: if (ejecutar_estricta(op, pila, &p)) return -1; break;
    case OP_IDIV: if (ejecutar_estricta(op, pila, &p)) return -1; break;
    case OP_MOD: if (ejecutar_estricta(op, pila, &p)) return -1; break;
    case OP_NEG: if (p < 1) return -1; pila[p - 1] = -pila[p - 1]; break;
    case OP_ABS: if (p < 1) return -1; pila[p - 1] = fabs(pila[p - 1]); break;
    case OP_SQRT: if (ejecutar_estricta(op, pila, &p)) return -1; break;
    case OP_CEILING: if (p < 1) return -1; pila[p - 1] = ay_techo(pila[p - 1]); break;
    case OP_FLOOR: if (p < 1) return -1; pila[p - 1] = ay_suelo(pila[p - 1]); break;
    case OP_ROUND: if (p < 1) return -1; pila[p - 1] = ay_redondeo(pila[p - 1]); break;
    case OP_TRUNCATE: if (p < 1) return -1; pila[p - 1] = ay_truncar(pila[p - 1]); break;
    case OP_SIN: if (p < 1) return -1; pila[p - 1] = ay_seno(pila[p - 1]); break;
    case OP_COS: if (p < 1) return -1; pila[p - 1] = ay_coseno(pila[p - 1]); break;
    case OP_LN: if (ejecutar_estricta(op, pila, &p)) return -1; break;
    case OP_LOG: if (ejecutar_estricta(op, pila, &p)) return -1; break;
    case OP_CVI: if (p < 1) return -1; pila[p - 1] = ay_truncar(pila[p - 1]); break;
    case OP_CVR: if (p < 1) return -1; break;  // todo es doble: no hay nada que hacer
    case OP_ATAN: if (p < 2) return -1; pila[p - 2] = ay_atan(pila[p - 2], pila[p - 1]); p--; break;
    case OP_EXP: if (p < 2) return -1; pila[p - 2] = ay_exp(pila[p - 2], pila[p - 1]); p--; break;
    case OP_AND: if (p < 2) return -1; pila[p - 2] = ay_and(pila[p - 2], pila[p - 1]); p--; break;
    case OP_OR: if (p < 2) return -1; pila[p - 2] = ay_or(pila[p - 2], pila[p - 1]); p--; break;
    case OP_XOR: if (p < 2) return -1; pila[p - 2] = ay_xor(pila[p - 2], pila[p - 1]); p--; break;
    case OP_BITSHIFT: if (ejecutar_estricta(op, pila, &p)) return -1; break;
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
            if (it->salida_temprana && it->a->n >= 2 &&
                it->a->items[it->a->n - 1].tipo == IT_IF) {
                int np = it->a->n - 1;
                const Item *ult = &it->a->items[np];
                for (int r = 0; r < it->repeticiones; r++) {
                    for (int k = 0; k < np; k++) {
                        const Item *pk = &it->a->items[k];
                        if (pk->tipo == IT_NUM) {
                            if (*prof >= JIT_PILA_MAX) return -1;
                            pila[(*prof)++] = pk->num;
                        } else if (pk->tipo == IT_OP) {
                            if (ejecutar_op(pk->op, pila, prof)) return -1;
                        } else {
                            return -1;
                        }
                    }
                    if (*prof < 1) return -1;
                    double v = pila[--(*prof)];
                    if (!verdadero(v)) break;  // punto fijo: resto idéntico
                    if (ejecutar_bloque(ult->a, pila, prof)) return -1;
                }
            } else {
                for (int r = 0; r < it->repeticiones; r++)
                    if (ejecutar_bloque(it->a, pila, prof)) return -1;
            }
            break;
        default:
            return -1;
        }
        // Aserción de la verificación: la sombra demuestra que la profundidad se
        // queda en [0, JIT_PILA_MAX]. El código nativo ya no comprueba el
        // desbordamiento en cada empuje (lo garantiza el guardián de entrada),
        // así que un fallo de la sombra se ve aquí antes que en memoria.
        assert(*prof >= 0 && *prof <= JIT_PILA_MAX);
    }
    return 0;
}

// prof_final, si no es NULL, recibe la profundidad que queda en la pila.
static int ejecutar_arbol(const Bloque *raiz, const double *entrada, int nin, double *salida, int nout,
                          int *prof_final) {
    double pila[JIT_PILA_MAX + JIT_CONTADORES];
    if (nin < 0 || nin > JIT_PILA_MAX || nout < 0) return -1;
    for (int i = 0; i < nin; i++) pila[i] = entrada ? entrada[i] : 0.0;
    int prof = nin;
    if (ejecutar_bloque(raiz, pila, &prof)) return -1;
    if (prof < nout) return -1;
    if (prof_final) *prof_final = prof;
    for (int i = 0; i < nout; i++) salida[i] = pila[prof - nout + i];
    return 0;
}

int jit_interpretar(const uint8_t *codigo, size_t n, const double *entrada, int nin,
                    double *salida, int nout) {
    Bloque *raiz = analizar(codigo, n);
    if (!raiz) return -1;
    int r = ejecutar_arbol(raiz, entrada, nin, salida, nout, NULL);
    bloque_libre(raiz);
    return r;
}

#endif  // JIT_INTERPRETE

#if defined(JIT_NATIVO)

// ------------------------------------------------------------------ generación común
//
// La misma lógica para las dos arquitecturas: el backend solo aporta las
// instrucciones. Registros abstractos:
//   F0, F1   caché de la pila (los dos valores de arriba)
//   F2, F3   reservados para el backend
//   F4..F6   temporales de las operaciones
//   I_BASE   puntero al inicio de la pila de valores
//   I_SP     profundidad de la parte volcada a memoria (en elementos)
//   I_TMP    temporal entero
//   I_TMP2   segundo temporal entero
//   I_RET    valor de retorno
//   I_ARG0, I_ARG1  argumentos de las llamadas a los ayudantes
enum { F0 = 0, F1, F2, F3, F4, F5, F6 };
enum { I_BASE = 0, I_SP, I_TMP, I_TMP2, I_RET, I_ARG0, I_ARG1 };
enum { DIR_BASE = 0, DIR_INDICE };
enum { F_ADD = 1, F_SUB, F_MUL, F_DIV, F_SQRT, F_NEG, F_ABS };
enum { C_EQ = 1, C_NE, C_GT, C_GE, C_LT, C_LE };
enum { CC_EQ = 1, CC_NE, CC_LT, CC_GE, CC_GT, CC_LE };

static void ar_prologo(Codigo *c);
static void ar_epilogo(Codigo *c);
static void ar_retorno_prof(Codigo *c);
static void ar_retorno_error(Codigo *c);
static void ar_cargar_f(Codigo *c, int freg, int tipo, int base, int desp);
static void ar_guardar_f(Codigo *c, int tipo, int base, int desp, int freg);
static void ar_guardar_i(Codigo *c, int base, int desp, int ireg);
static void ar_mover_f(Codigo *c, int dst, int src);
static void ar_const_f(Codigo *c, int freg, double v);
static void ar_mover_i(Codigo *c, int dst, int src);
static void ar_const_i(Codigo *c, int ireg, int64_t v);
static void ar_sumar_i(Codigo *c, int dst, int64_t k);
static void ar_restar_i(Codigo *c, int dst, int64_t k);
static void ar_cmp_i_imm(Codigo *c, int ireg, int64_t v);
static void ar_op_f(Codigo *c, int op, int dst, int a, int b);
static void ar_cmp_f(Codigo *c, int op, int dst, int a, int b);
static void ar_llamar(Codigo *c, void *fn);
static void ar_salto(Codigo *c, int etiqueta);
static void ar_salto_cond(Codigo *c, int cond, int etiqueta);
static void ar_salto_si_falso(Codigo *c, int freg, int etiqueta);
static void ar_salto_si_nan(Codigo *c, int freg, int etiqueta);
static void ar_bucle_fin(Codigo *c, int desp, int etiqueta);

static void *memoria_ejecutable(size_t tam);
static void escribir_codigo(void *dst, const uint8_t *src, size_t n);

typedef struct {
    Codigo *c;
    // Caché de la pila: los `cache` valores de arriba viven en F0..F(cache-1)
    // sin volcar, y la cima es F(cache-1) (F0 con cache 1, F1 con cache 2). La
    // memoria guarda I_SP elementos por debajo. gen_volcar() deja cache = 0 y la
    // profundidad total en I_SP; gen_desapilar() saca la cima; gen_apilar()
    // mete una nueva.
    int cache;
    int etiqueta_error;
    int nivel_bucle;
    int bucles;  // tramos repetidos compilados como bucle
} Gen;

static void gen_bloque(Gen *g, const Bloque *b);

// Comprueba que la profundidad total (memoria + caché) no llega a JIT_PILA_MAX.
// El guardián de entrada ya lo garantiza con el máximo de la sombra, así que en
// compilación normal no se emite; JIT_COMPROBAR_PILA las recupera por operador
// para depurar el generador.
static void gen_comprobar_espacio(Gen *g) {
#if defined(JIT_COMPROBAR_PILA)
    ar_cmp_i_imm(g->c, I_SP, JIT_PILA_MAX - g->cache);
    ar_salto_cond(g->c, CC_GE, g->etiqueta_error);
#else
    (void)g;
#endif
}

// Apila el valor de un temporal (F4..F6). Nunca se le pasa F0 ni F1.
static void gen_apilar(Gen *g, int freg) {
    Codigo *c = g->c;
    gen_comprobar_espacio(g);
    if (g->cache == 0) {
        ar_mover_f(c, F0, freg);
        g->cache = 1;
    } else if (g->cache == 1) {
        ar_mover_f(c, F1, freg);  // F0 era la cima y baja a segundo
        g->cache = 2;
    } else {
        ar_guardar_f(c, DIR_INDICE, I_BASE, 0, F0);  // el segundo va a memoria
        ar_sumar_i(c, I_SP, 1);
        ar_mover_f(c, F0, F1);  // la cima pasa a segundo
        ar_mover_f(c, F1, freg);
    }
}

// Saca el valor de arriba y devuelve el registro que lo tiene (F0 o F1).
static int gen_desapilar(Gen *g) {
    Codigo *c = g->c;
    if (g->cache > 0) return --g->cache;
    ar_cmp_i_imm(c, I_SP, 0);
    ar_salto_cond(c, CC_EQ, g->etiqueta_error);
    ar_restar_i(c, I_SP, 1);
    ar_cargar_f(c, F0, DIR_INDICE, I_BASE, 0);
    return F0;
}

// Vuelca la caché a memoria: al terminar, la profundidad en I_SP es la total.
static void gen_volcar(Gen *g) {
    Codigo *c = g->c;
    if (g->cache >= 1) ar_guardar_f(c, DIR_INDICE, I_BASE, 0, F0);
    if (g->cache >= 2) ar_guardar_f(c, DIR_INDICE, I_BASE, 8, F1);
    if (g->cache) ar_sumar_i(c, I_SP, g->cache);
    g->cache = 0;
}

static void gen_binaria(Gen *g, int op) {
    Codigo *c = g->c;
    if (g->cache == 2) {
        // F0 es el izquierdo y F1 el derecho (la cima): el resultado se queda
        // en F0, que pasa a ser la cima con cache = 1.
        ar_op_f(c, op, F0, F0, F1);
        g->cache = 1;
        return;
    }
    int der = gen_desapilar(g);
    if (der != F5) ar_mover_f(c, F5, der);
    int izq = gen_desapilar(g);
    if (izq != F6) ar_mover_f(c, F6, izq);
    ar_op_f(c, op, F4, F6, F5);
    gen_apilar(g, F4);
}

static void gen_unaria(Gen *g, int op) {
    Codigo *c = g->c;
    if (g->cache > 0) {
        // La cima es F(cache-1): se opera en su sitio y la profundidad no cambia.
        int r = g->cache - 1;
        ar_op_f(c, op, r, r, r);
        return;
    }
    int a = gen_desapilar(g);
    if (a != F5) ar_mover_f(c, F5, a);
    ar_op_f(c, op, F4, F5, F5);
    gen_apilar(g, F4);
}

static void gen_comparar(Gen *g, int op) {
    Codigo *c = g->c;
    if (g->cache == 2) {
        // Igual que gen_binaria: compara el izquierdo (F0) con el derecho (F1).
        ar_cmp_f(c, op, F0, F0, F1);
        g->cache = 1;
        return;
    }
    int der = gen_desapilar(g);
    if (der != F5) ar_mover_f(c, F5, der);
    int izq = gen_desapilar(g);
    if (izq != F6) ar_mover_f(c, F6, izq);
    ar_cmp_f(c, op, F4, F6, F5);
    gen_apilar(g, F4);
}

// Llama a un ayudante C con nargs valores de la pila y deja el resultado encima.
static void gen_ayudante(Gen *g, void *fn, int nargs) {
    Codigo *c = g->c;
    gen_volcar(g);
    ar_cmp_i_imm(c, I_SP, nargs);
    ar_salto_cond(c, CC_LT, g->etiqueta_error);
    for (int i = 0; i < nargs; i++)
        ar_cargar_f(c, i, DIR_INDICE, I_BASE, (i - nargs) * 8);
    ar_llamar(c, fn);
    ar_guardar_f(c, DIR_INDICE, I_BASE, -nargs * 8, F0);
    ar_restar_i(c, I_SP, nargs - 1);
}

// Como gen_ayudante, pero para los ayudantes que señalan un error del PLRM con
// NaN: si el resultado es NaN, se salta al camino de error.
static void gen_ayudante_fallable(Gen *g, void *fn, int nargs) {
    gen_ayudante(g, fn, nargs);
    ar_salto_si_nan(g->c, F0, g->etiqueta_error);
}

// Ayudante de copy/index/roll: recibe (pila, profundidad) y devuelve la nueva
// profundidad o -1.
static void gen_ayudante_pila(Gen *g, void *fn) {
    Codigo *c = g->c;
    gen_volcar(g);
    ar_cmp_i_imm(c, I_SP, 1);
    ar_salto_cond(c, CC_LT, g->etiqueta_error);
    ar_mover_i(c, I_ARG0, I_BASE);
    ar_mover_i(c, I_ARG1, I_SP);
    ar_llamar(c, fn);
    ar_cmp_i_imm(c, I_RET, 0);
    ar_salto_cond(c, CC_LT, g->etiqueta_error);
    ar_mover_i(c, I_SP, I_RET);
}

static void gen_if(Gen *g, const Bloque *rama) {
    Codigo *c = g->c;
    int t = gen_desapilar(g);
    if (t != F4) ar_mover_f(c, F4, t);
    gen_volcar(g);
    int fin = etiqueta_nueva(c);
    ar_salto_si_falso(c, F4, fin);
    gen_bloque(g, rama);
    gen_volcar(g);
    etiqueta_marca(c, fin);
}

static void gen_ifelse(Gen *g, const Bloque *si, const Bloque *no) {
    Codigo *c = g->c;
    int t = gen_desapilar(g);
    if (t != F4) ar_mover_f(c, F4, t);
    gen_volcar(g);
    int l_no = etiqueta_nueva(c);
    int fin = etiqueta_nueva(c);
    ar_salto_si_falso(c, F4, l_no);
    gen_bloque(g, si);
    gen_volcar(g);
    ar_salto(c, fin);
    etiqueta_marca(c, l_no);
    gen_bloque(g, no);
    gen_volcar(g);
    etiqueta_marca(c, fin);
}

static void gen_op(Gen *g, uint8_t op);
static void gen_bloque_items(Gen *g, const Item *items, int n);

static int entero_corto(double v, int *out) {
    if (!isfinite(v) || v < -1024.0 || v > 1024.0) return 0;
    int i = (int)v;
    if ((double)i != v) return 0;
    *out = i;
    return 1;
}

static void gen_bucle(Gen *g, const Item *it) {
    Codigo *c = g->c;
    if (g->nivel_bucle >= JIT_CONTADORES) {
        c->error = 1;
        return;
    }
    gen_volcar(g);
    int nivel = g->nivel_bucle++;
    g->bucles++;
    int desp = (JIT_PILA_MAX + nivel) * 8;
    ar_const_i(c, I_TMP, it->repeticiones);
    ar_guardar_i(c, I_BASE, desp, I_TMP);
    int ini = etiqueta_nueva(c);
    etiqueta_marca(c, ini);
    if (it->salida_temprana && it->a->n >= 2 &&
        it->a->items[it->a->n - 1].tipo == IT_IF) {
        // La condición no altera las ranuras de entrada: cuando da falso una
        // vez, la pila queda igual para todas las iteraciones restantes.
        int salir = etiqueta_nueva(c);
        int np = it->a->n - 1;
        gen_bloque_items(g, it->a->items, np);
        int t = gen_desapilar(g);
        if (t != F4) ar_mover_f(c, F4, t);
        gen_volcar(g);
        ar_salto_si_falso(c, F4, salir);
        gen_bloque(g, it->a->items[np].a);
        gen_volcar(g);
        ar_bucle_fin(c, desp, ini);
        etiqueta_marca(c, salir);
    } else {
        gen_bloque(g, it->a);
        gen_volcar(g);
        ar_bucle_fin(c, desp, ini);
    }
    g->nivel_bucle--;
}

static void gen_op(Gen *g, uint8_t op) {
    Codigo *c = g->c;
    switch (op) {
    case OP_ADD: gen_binaria(g, F_ADD); break;
    case OP_SUB: gen_binaria(g, F_SUB); break;
    case OP_MUL: gen_binaria(g, F_MUL); break;
    case OP_DIV: gen_ayudante_fallable(g, (void *)ay_div, 2); break;
    case OP_NEG: gen_unaria(g, F_NEG); break;
    case OP_ABS: gen_unaria(g, F_ABS); break;
    case OP_SQRT: gen_ayudante_fallable(g, (void *)ay_sqrt, 1); break;
    case OP_EQ: gen_comparar(g, C_EQ); break;
    case OP_NE: gen_comparar(g, C_NE); break;
    case OP_GT: gen_comparar(g, C_GT); break;
    case OP_GE: gen_comparar(g, C_GE); break;
    case OP_LT: gen_comparar(g, C_LT); break;
    case OP_LE: gen_comparar(g, C_LE); break;
    case OP_IDIV: gen_ayudante_fallable(g, (void *)ay_idiv, 2); break;
    case OP_MOD: gen_ayudante_fallable(g, (void *)ay_mod, 2); break;
    case OP_AND: gen_ayudante(g, (void *)ay_and, 2); break;
    case OP_OR: gen_ayudante(g, (void *)ay_or, 2); break;
    case OP_XOR: gen_ayudante(g, (void *)ay_xor, 2); break;
    case OP_BITSHIFT: gen_ayudante_fallable(g, (void *)ay_bitshift, 2); break;
    case OP_ATAN: gen_ayudante(g, (void *)ay_atan, 2); break;
    case OP_EXP: gen_ayudante(g, (void *)ay_exp, 2); break;
    case OP_NOT: gen_ayudante(g, (void *)ay_not, 1); break;
    case OP_SIN: gen_ayudante(g, (void *)ay_seno, 1); break;
    case OP_COS: gen_ayudante(g, (void *)ay_coseno, 1); break;
    case OP_LN: gen_ayudante_fallable(g, (void *)ay_ln, 1); break;
    case OP_LOG: gen_ayudante_fallable(g, (void *)ay_log, 1); break;
    case OP_CEILING: gen_ayudante(g, (void *)ay_techo, 1); break;
    case OP_FLOOR: gen_ayudante(g, (void *)ay_suelo, 1); break;
    case OP_ROUND: gen_ayudante(g, (void *)ay_redondeo, 1); break;
    case OP_TRUNCATE: gen_ayudante(g, (void *)ay_truncar, 1); break;
    case OP_CVI: gen_ayudante(g, (void *)ay_truncar, 1); break;
    case OP_CVR: break;  // todo es doble
    case OP_TRUE:
        ar_const_f(c, F4, 1.0);
        gen_apilar(g, F4);
        break;
    case OP_FALSE:
        ar_const_f(c, F4, 0.0);
        gen_apilar(g, F4);
        break;
    case OP_DUP: {
        int a = gen_desapilar(g);
        if (a != F5) ar_mover_f(c, F5, a);
        gen_apilar(g, F5);
        gen_apilar(g, F5);
        break;
    }
    case OP_EXCH: {
        int a = gen_desapilar(g);
        if (a != F5) ar_mover_f(c, F5, a);
        int b = gen_desapilar(g);
        if (b != F6) ar_mover_f(c, F6, b);
        gen_apilar(g, F5);
        gen_apilar(g, F6);
        break;
    }
    case OP_POP:
        (void)gen_desapilar(g);
        break;
    case OP_COPY: gen_ayudante_pila(g, (void *)ay_copy); break;
    case OP_INDEX: gen_ayudante_pila(g, (void *)ay_index); break;
    case OP_ROLL: gen_ayudante_pila(g, (void *)ay_roll); break;
    default:
        c->error = 1;
        break;
    }
}

static void gen_bloque_items(Gen *g, const Item *items, int n) {
    Codigo *c = g->c;
    for (int i = 0; i < n && !c->error; i++) {
        // Mirilla para manipulaciones de pila con argumentos constantes: evita
        // volcar y llamar a los ayudantes en C en los bucles internos.
        if (i + 1 < n && items[i].tipo == IT_NUM && items[i + 1].tipo == IT_OP) {
            int k = 0;
            uint8_t op = items[i + 1].op;
            if (op == OP_INDEX && entero_corto(items[i].num, &k) && k >= 0 && k <= 16) {
                gen_volcar(g);
                ar_cmp_i_imm(c, I_SP, k + 1);
                ar_salto_cond(c, CC_LT, g->etiqueta_error);
                ar_cargar_f(c, F4, DIR_INDICE, I_BASE, -(k + 1) * 8);
                gen_apilar(g, F4);
                i++;
                continue;
            }
            if (op == OP_COPY && entero_corto(items[i].num, &k) && k >= 1 && k <= 8) {
                if (k == 1) {
                    gen_op(g, OP_DUP);
                } else {
                    gen_volcar(g);
                    ar_cmp_i_imm(c, I_SP, k);
                    ar_salto_cond(c, CC_LT, g->etiqueta_error);
                    ar_cmp_i_imm(c, I_SP, JIT_PILA_MAX - k);
                    ar_salto_cond(c, CC_GT, g->etiqueta_error);
                    for (int j = 0; j < k; j++) {
                        ar_cargar_f(c, F4, DIR_INDICE, I_BASE, (j - k) * 8);
                        ar_guardar_f(c, DIR_INDICE, I_BASE, j * 8, F4);
                    }
                    ar_sumar_i(c, I_SP, k);
                }
                i++;
                continue;
            }
        }
        if (i + 2 < n && items[i].tipo == IT_NUM && items[i + 1].tipo == IT_NUM &&
            items[i + 2].tipo == IT_OP && items[i + 2].op == OP_ROLL) {
            int nn = 0, jj = 0;
            if (entero_corto(items[i].num, &nn) && entero_corto(items[i + 1].num, &jj) &&
                nn >= 2 && nn <= 3) {
                int j = jj % nn;
                if (j < 0) j += nn;
                gen_volcar(g);
                ar_cmp_i_imm(c, I_SP, nn);
                ar_salto_cond(c, CC_LT, g->etiqueta_error);
                if (nn == 2 && j == 1) {
                    ar_cargar_f(c, F4, DIR_INDICE, I_BASE, -16);
                    ar_cargar_f(c, F5, DIR_INDICE, I_BASE, -8);
                    ar_guardar_f(c, DIR_INDICE, I_BASE, -16, F5);
                    ar_guardar_f(c, DIR_INDICE, I_BASE, -8, F4);
                } else if (nn == 3 && j == 1) {
                    ar_cargar_f(c, F4, DIR_INDICE, I_BASE, -24);
                    ar_cargar_f(c, F5, DIR_INDICE, I_BASE, -16);
                    ar_cargar_f(c, F6, DIR_INDICE, I_BASE, -8);
                    ar_guardar_f(c, DIR_INDICE, I_BASE, -24, F6);
                    ar_guardar_f(c, DIR_INDICE, I_BASE, -16, F4);
                    ar_guardar_f(c, DIR_INDICE, I_BASE, -8, F5);
                } else if (nn == 3 && j == 2) {
                    ar_cargar_f(c, F4, DIR_INDICE, I_BASE, -24);
                    ar_cargar_f(c, F5, DIR_INDICE, I_BASE, -16);
                    ar_cargar_f(c, F6, DIR_INDICE, I_BASE, -8);
                    ar_guardar_f(c, DIR_INDICE, I_BASE, -24, F5);
                    ar_guardar_f(c, DIR_INDICE, I_BASE, -16, F6);
                    ar_guardar_f(c, DIR_INDICE, I_BASE, -8, F4);
                }
                i += 2;
                continue;
            }
        }
        const Item *it = &items[i];
        switch (it->tipo) {
        case IT_NUM:
            ar_const_f(c, F4, it->num);
            gen_apilar(g, F4);
            break;
        case IT_OP:
            gen_op(g, it->op);
            break;
        case IT_IF:
            gen_if(g, it->a);
            break;
        case IT_IFELSE:
            gen_ifelse(g, it->a, it->b);
            break;
        case IT_BUCLE:
            gen_bucle(g, it);
            break;
        default:
            c->error = 1;
            break;
        }
    }
}

static void gen_bloque(Gen *g, const Bloque *b) {
    gen_bloque_items(g, b->items, b->n);
}

static JitFunc *generar_nativo(const Bloque *raiz, int maximo_pila) {
    Codigo c;
    memset(&c, 0, sizeof c);
    Gen g;
    memset(&g, 0, sizeof g);
    g.c = &c;
    g.etiqueta_error = etiqueta_nueva(&c);
    ar_prologo(&c);
    // Guardián único de pila: la sombra demuestra que, sobre la profundidad de
    // entrada, el programa no sube más de maximo_pila, así que basta con
    // comprobar la de entrada una vez. Es conservador con las ramas (rechaza
    // alguna entrada que no llegaría a desbordar por la rama tomada), pero nunca
    // deja pasar un desbordamiento.
    if (maximo_pila > 0) {
        ar_cmp_i_imm(&c, I_SP, JIT_PILA_MAX - maximo_pila);
        ar_salto_cond(&c, CC_GT, g.etiqueta_error);
    }
    gen_bloque(&g, raiz);
    gen_volcar(&g);
    ar_retorno_prof(&c);
    int fin = etiqueta_nueva(&c);
    ar_salto(&c, fin);
    etiqueta_marca(&c, g.etiqueta_error);
    ar_retorno_error(&c);
    etiqueta_marca(&c, fin);
    ar_epilogo(&c);
    parches_resolver(&c);
    if (c.error || c.n == 0) {
        codigo_libre(&c);
        return NULL;
    }
    size_t tam = (c.n + 15) & ~(size_t)15;
    void *mem = memoria_ejecutable(tam);
    if (!mem) {
        codigo_libre(&c);
        return NULL;
    }
    escribir_codigo(mem, c.datos, c.n);
    JitFunc *f = a_calloc(1, sizeof *f);
    if (!f) {
        munmap(mem, tam);
        codigo_libre(&c);
        return NULL;
    }
    f->fn = (FnNativa)mem;
    f->memoria = mem;
    f->tam = tam;
    f->bucles = g.bucles;
    codigo_libre(&c);
    return f;
}

#endif  // JIT_NATIVO

// ------------------------------------------------------------------ backend ARM64

#if defined(JIT_ARM64)

// Registros reales:
//   d0, d1     caché de pila        d4..d6  temporales
//   x19        pila                x20     profundidad (elementos)
//   x21, x22   temporales          x16     rascador
enum { X_BASE = 19, X_SP = 20, X_TMP = 21, X_TMP2 = 22, X_RASCADOR = 16 };

static int arm_reg_i(int ireg) {
    switch (ireg) {
    case I_BASE: return X_BASE;
    case I_SP: return X_SP;
    case I_TMP: return X_TMP;
    case I_TMP2: return X_TMP2;
    case I_ARG0:
    case I_RET: return 0;
    case I_ARG1: return 1;
    default: return 0;
    }
}

static void arm(Codigo *c, uint32_t v) { codigo32(c, v); }

// Prepara el registro de índice [x_sp + desp/8] y lo devuelve: x20 si no hay
// desplazamiento, o x16 (desp en bytes; x20 cuenta elementos y la dirección se
// escala por 8 al indexar).
static int arm_indice(Codigo *c, int desp) {
    if (desp == 0) return X_SP;
    int el = desp / 8;
    if (el > 0) arm(c, 0x91000000u | ((uint32_t)el << 10) | ((uint32_t)X_SP << 5) | X_RASCADOR);
    else arm(c, 0xD1000000u | ((uint32_t)(-el) << 10) | ((uint32_t)X_SP << 5) | X_RASCADOR);
    return X_RASCADOR;
}

static void ar_cargar_f(Codigo *c, int freg, int tipo, int base, int desp) {
    if (tipo == DIR_BASE) {
        int r = arm_reg_i(base);
        arm(c, 0xFD400000u | (((uint32_t)(desp / 8) & 0xFFFu) << 10) | ((uint32_t)r << 5) | (uint32_t)freg);
    } else {
        int indice = arm_indice(c, desp);
        arm(c, 0xFC600000u | ((uint32_t)indice << 16) | 0x7800u | ((uint32_t)X_BASE << 5) | (uint32_t)freg);
    }
}

static void ar_guardar_f(Codigo *c, int tipo, int base, int desp, int freg) {
    if (tipo == DIR_BASE) {
        int r = arm_reg_i(base);
        arm(c, 0xFD000000u | (((uint32_t)(desp / 8) & 0xFFFu) << 10) | ((uint32_t)r << 5) | (uint32_t)freg);
    } else {
        int indice = arm_indice(c, desp);
        arm(c, 0xFC200000u | ((uint32_t)indice << 16) | 0x7800u | ((uint32_t)X_BASE << 5) | (uint32_t)freg);
    }
}

static void ar_guardar_i(Codigo *c, int base, int desp, int ireg) {
    int t = arm_reg_i(ireg), r = arm_reg_i(base);
    arm(c, 0xF9000000u | (((uint32_t)(desp / 8) & 0xFFFu) << 10) | ((uint32_t)r << 5) | (uint32_t)t);
}

static void ar_mover_f(Codigo *c, int dst, int src) {
    if (dst == src) return;
    arm(c, 0x1E604000u | ((uint32_t)src << 5) | (uint32_t)dst);  // fmov dd, dn
}

static void ar_mover_i(Codigo *c, int dst, int src) {
    int d = arm_reg_i(dst), s = arm_reg_i(src);
    if (d == s) return;
    arm(c, 0xAA0003E0u | ((uint32_t)s << 16) | (uint32_t)d);  // orr xd, xzr, xs
}

// Carga un valor de 64 bits con movz/movk (los trozos nulos no hacen falta).
static void arm_mov_ancho(Codigo *c, int xd, uint64_t v) {
    arm(c, 0xD2800000u | ((uint32_t)(v & 0xFFFF) << 5) | (uint32_t)xd);
    for (int hw = 1; hw < 4; hw++) {
        uint32_t trozo = (uint32_t)((v >> (16 * hw)) & 0xFFFF);
        if (trozo) arm(c, 0xF2800000u | ((uint32_t)hw << 21) | (trozo << 5) | (uint32_t)xd);
    }
}

static void ar_const_i(Codigo *c, int ireg, int64_t v) { arm_mov_ancho(c, arm_reg_i(ireg), (uint64_t)v); }

static void ar_const_f(Codigo *c, int freg, double v) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);
    arm_mov_ancho(c, X_RASCADOR, bits);
    arm(c, 0x9E670000u | ((uint32_t)X_RASCADOR << 5) | (uint32_t)freg);  // fmov d, x16
}

static void ar_sumar_i(Codigo *c, int dst, int64_t k) {
    int d = arm_reg_i(dst);
    while (k > 0) {
        uint32_t paso = k > 4095 ? 4095 : (uint32_t)k;
        arm(c, 0x91000000u | (paso << 10) | ((uint32_t)d << 5) | (uint32_t)d);
        k -= paso;
    }
    while (k < 0) {
        uint32_t paso = -k > 4095 ? 4095 : (uint32_t)(-k);
        arm(c, 0xD1000000u | (paso << 10) | ((uint32_t)d << 5) | (uint32_t)d);
        k += paso;
    }
}

static void ar_restar_i(Codigo *c, int dst, int64_t k) { ar_sumar_i(c, dst, -k); }

static void ar_cmp_i_imm(Codigo *c, int ireg, int64_t v) {
    int r = arm_reg_i(ireg);
    if (v >= 0 && v <= 4095) {
        arm(c, 0xF1000000u | ((uint32_t)v << 10) | ((uint32_t)r << 5) | 31);  // subs xzr, xr, #v
    } else {
        arm_mov_ancho(c, X_RASCADOR, (uint64_t)v);
        arm(c, 0xEB00001Fu | ((uint32_t)X_RASCADOR << 16) | ((uint32_t)r << 5));  // subs xzr, xr, x16
    }
}

static void ar_op_f(Codigo *c, int op, int dst, int a, int b) {
    uint32_t base;
    switch (op) {
    case F_ADD: base = 0x1E602800u; break;
    case F_SUB: base = 0x1E603800u; break;
    case F_MUL: base = 0x1E600800u; break;
    case F_DIV: base = 0x1E601800u; break;
    case F_SQRT:
        arm(c, 0x1E61C000u | ((uint32_t)a << 5) | (uint32_t)dst);
        return;
    case F_NEG:
        arm(c, 0x1E614000u | ((uint32_t)a << 5) | (uint32_t)dst);
        return;
    case F_ABS:
        arm(c, 0x1E60C000u | ((uint32_t)a << 5) | (uint32_t)dst);
        return;
    default:
        return;
    }
    arm(c, base | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)dst);
}

static void arm_salto_bruto(Codigo *c, uint32_t instr, int tipo, int etiqueta) {
    size_t pos = c->n;
    arm(c, instr);
    parche_anota(c, pos, tipo, etiqueta);
}

static void ar_cmp_f(Codigo *c, int op, int dst, int a, int b) {
    arm(c, 0x1E602000u | ((uint32_t)b << 16) | ((uint32_t)a << 5));  // fcmp da, db
    int cond;
    switch (op) {
    case C_EQ: cond = 0; break;   // EQ
    case C_NE: cond = 1; break;   // NE
    case C_GT: cond = 12; break;  // GT
    case C_GE: cond = 10; break;  // GE
    case C_LT: cond = 4; break;   // MI (en desordenado N=0: falso)
    case C_LE: cond = 9; break;   // LS (en desordenado C=1, Z=0: falso)
    default: cond = 0; break;
    }
    arm(c, 0x9A9F07E0u | ((uint32_t)(cond ^ 1) << 12) | (uint32_t)X_TMP2);  // cset x22, cond
    arm(c, 0x9E620000u | ((uint32_t)X_TMP2 << 5) | (uint32_t)dst);          // scvtf dd, x22
}

static void ar_llamar(Codigo *c, void *fn) {
    arm_mov_ancho(c, X_RASCADOR, (uint64_t)(uintptr_t)fn);
    arm(c, 0xD63F0000u | ((uint32_t)X_RASCADOR << 5));  // blr x16
}

static void ar_salto(Codigo *c, int etiqueta) { arm_salto_bruto(c, 0x14000000u, PARCHE_ARM_B, etiqueta); }

static void ar_salto_cond(Codigo *c, int cond, int etiqueta) {
    int cc;
    switch (cond) {
    case CC_EQ: cc = 0; break;
    case CC_NE: cc = 1; break;
    case CC_LT: cc = 11; break;
    case CC_GE: cc = 10; break;
    case CC_GT: cc = 12; break;
    case CC_LE: cc = 13; break;
    default: cc = 0; break;
    }
    arm_salto_bruto(c, 0x54000000u | (uint32_t)cc, PARCHE_ARM_COND, etiqueta);
}

static void ar_salto_si_falso(Codigo *c, int freg, int etiqueta) {
    arm(c, 0x1E602008u | ((uint32_t)freg << 5));  // fcmp dn, #0.0
    arm_salto_bruto(c, 0x54000000u, PARCHE_ARM_COND, etiqueta);       // b.eq (cero)
    arm_salto_bruto(c, 0x54000000u | 6u, PARCHE_ARM_COND, etiqueta);  // b.vs (NaN)
}

static void ar_salto_si_nan(Codigo *c, int freg, int etiqueta) {
    arm(c, 0x1E602000u | ((uint32_t)freg << 16) | ((uint32_t)freg << 5));  // fcmp dn, dn
    arm_salto_bruto(c, 0x54000000u | 6u, PARCHE_ARM_COND, etiqueta);       // b.vs (desordenado)
}

static void ar_bucle_fin(Codigo *c, int desp, int etiqueta) {
    uint32_t inm = ((uint32_t)(desp / 8) & 0xFFFu) << 10;
    arm(c, 0xF9400000u | inm | ((uint32_t)X_BASE << 5) | (uint32_t)X_TMP);   // ldr x21, [x19, #desp]
    arm(c, 0xF1000000u | (1u << 10) | ((uint32_t)X_TMP << 5) | (uint32_t)X_TMP);  // subs x21, x21, #1
    arm(c, 0xF9000000u | inm | ((uint32_t)X_BASE << 5) | (uint32_t)X_TMP);   // str x21, [x19, #desp]
    arm_salto_bruto(c, 0xB5000000u | (uint32_t)X_TMP, PARCHE_ARM_CBNZ, etiqueta);  // cbnz x21
}

static void ar_prologo(Codigo *c) {
    arm(c, 0xA9BD7BFDu);  // stp x29, x30, [sp, #-48]!
    arm(c, 0x910003FDu);  // mov x29, sp
    arm(c, 0xA90153F3u);  // stp x19, x20, [sp, #16]
    arm(c, 0xA9025BF5u);  // stp x21, x22, [sp, #32]
    arm(c, 0xAA0003F3u);  // mov x19, x0
    arm(c, 0xAA0103F4u);  // mov x20, x1
}

static void ar_epilogo(Codigo *c) {
    arm(c, 0xA94153F3u);  // ldp x19, x20, [sp, #16]
    arm(c, 0xA9425BF5u);  // ldp x21, x22, [sp, #32]
    arm(c, 0xA8C37BFDu);  // ldp x29, x30, [sp], #48
    arm(c, 0xD65F03C0u);  // ret
}

static void ar_retorno_prof(Codigo *c) { arm(c, 0xAA1403E0u); }  // mov x0, x20

static void ar_retorno_error(Codigo *c) { arm(c, 0x92800000u); }  // movn x0, #0 (-1)

static void ar_parchear(Codigo *c, size_t pos, int tipo, int64_t desp) {
    uint32_t w;
    if (c->error) return;  // ya falló la emisión: no se toca el búfer
    int64_t off = desp >> 2;  // desplazamiento en instrucciones (desp es múltiplo de 4)
    // Fuera de rango el campo imm se truncaría y el salto caería en cualquier
    // sitio (SIGBUS en funcion_enorme): se aborta la compilación y se usa el intérprete.
    switch (tipo) {
    case PARCHE_ARM_B:
        if ((desp & 3) != 0 || off < -(1LL << 25) || off >= (1LL << 25)) {
            c->error = 1;
            return;
        }
        break;
    case PARCHE_ARM_COND:
    case PARCHE_ARM_CBNZ:
        if ((desp & 3) != 0 || off < -(1LL << 18) || off >= (1LL << 18)) {
            c->error = 1;
            return;
        }
        break;
    default:
        break;
    }
    codigo_leer32(c, pos, &w);
    switch (tipo) {
    case PARCHE_ARM_B:
        w |= ((uint32_t)off) & 0x03FFFFFFu;
        break;
    case PARCHE_ARM_COND:
    case PARCHE_ARM_CBNZ:
        w |= (((uint32_t)off) & 0x7FFFFu) << 5;
        break;
    default:
        break;
    }
    codigo_escribir32(c, pos, w);
}

#endif  // JIT_ARM64

// ------------------------------------------------------------------ backend x86-64

#if defined(JIT_X86_64)

// Registros reales:
//   xmm0, xmm1  caché            xmm2, xmm3  reservados
//   xmm4..xmm6  temporales
//   rbx         pila             r12         profundidad (elementos)
//   r13, r14    temporales       rax         retorno / rascador
//   rdi, rsi    argumentos
enum { X_AX = 0, X_CX = 1, X_DX = 2, X_BX = 3, X_SP = 4, X_BP = 5, X_SI = 6, X_DI = 7, X_R12 = 12, X_R13 = 13, X_R14 = 14 };

static int x64_reg_i(int ireg) {
    switch (ireg) {
    case I_BASE: return X_BX;
    case I_SP: return X_R12;
    case I_TMP: return X_R13;
    case I_TMP2: return X_R14;
    case I_RET: return X_AX;
    case I_ARG0: return X_DI;
    case I_ARG1: return X_SI;
    default: return X_AX;
    }
}

static void x64_rex(Codigo *c, int w, int r, int x, int b) {
    uint8_t v = (uint8_t)(0x40 | (w ? 8 : 0) | (r ? 4 : 0) | (x ? 2 : 0) | (b ? 1 : 0));
    if (v != 0x40) codigo8(c, v);
}

static void x64_modrm(Codigo *c, int mod, int reg, int rm) {
    codigo8(c, (uint8_t)((mod << 6) | ((reg & 7) << 3) | (rm & 7)));
}

// [base + desp]; base es rbx, r13 o r14 (nunca rsp/r12, que exigirían SIB).
static void x64_mem(Codigo *c, int reg, int base, int32_t desp) {
    int b = base & 7;
    int mod;
    if (desp == 0 && b != 5) mod = 0;
    else if (desp >= -128 && desp <= 127) mod = 1;
    else mod = 2;
    x64_modrm(c, mod, reg, b);
    if (mod == 1) codigo8(c, (uint8_t)desp);
    else if (mod == 2) codigo32(c, (uint32_t)desp);
}

// [rbx + r12*8 + desp]
static void x64_mem_indice(Codigo *c, int reg, int32_t desp) {
    int mod = desp == 0 ? 0 : (desp >= -128 && desp <= 127) ? 1 : 2;
    x64_modrm(c, mod, reg, 4);
    codigo8(c, 0xE3);  // escala 8, índice r12, base rbx
    if (mod == 1) codigo8(c, (uint8_t)desp);
    else if (mod == 2) codigo32(c, (uint32_t)desp);
}

static void x64_movsd_mem(Codigo *c, int xmm, int cargar, int tipo, int base, int32_t desp) {
    codigo8(c, 0xF2);
    x64_rex(c, 0, xmm >= 8, tipo == DIR_INDICE, tipo == DIR_BASE && base >= 8);
    codigo8(c, 0x0F);
    codigo8(c, cargar ? 0x10 : 0x11);
    if (tipo == DIR_INDICE) x64_mem_indice(c, xmm & 7, desp);
    else x64_mem(c, xmm & 7, base, desp);
}

static void ar_cargar_f(Codigo *c, int freg, int tipo, int base, int desp) {
    x64_movsd_mem(c, freg, 1, tipo, base, desp);
}

static void ar_guardar_f(Codigo *c, int tipo, int base, int desp, int freg) {
    x64_movsd_mem(c, freg, 0, tipo, base, desp);
}

static void x64_cargar_i(Codigo *c, int dst, int base, int32_t desp) {
    x64_rex(c, 1, dst >= 8, 0, base >= 8);
    codigo8(c, 0x8B);
    x64_mem(c, dst & 7, base, desp);
}

static void x64_guardar_i(Codigo *c, int base, int32_t desp, int src) {
    x64_rex(c, 1, src >= 8, 0, base >= 8);
    codigo8(c, 0x89);
    x64_mem(c, src & 7, base, desp);
}

static void ar_guardar_i(Codigo *c, int base, int desp, int ireg) {
    x64_guardar_i(c, x64_reg_i(base), desp, x64_reg_i(ireg));
}

static void x64_movsd_rr(Codigo *c, int dst, int src) {
    if (dst == src) return;
    codigo8(c, 0xF2);
    x64_rex(c, 0, dst >= 8, 0, src >= 8);
    codigo8(c, 0x0F);
    codigo8(c, 0x10);
    x64_modrm(c, 3, dst & 7, src & 7);
}

static void ar_mover_f(Codigo *c, int dst, int src) { x64_movsd_rr(c, dst, src); }

static void x64_mov_i(Codigo *c, int dst, int src) {
    if (dst == src) return;
    x64_rex(c, 1, src >= 8, 0, dst >= 8);
    codigo8(c, 0x89);
    x64_modrm(c, 3, src & 7, dst & 7);
}

static void ar_mover_i(Codigo *c, int dst, int src) {
    x64_mov_i(c, x64_reg_i(dst), x64_reg_i(src));
}

static void x64_mov_i_imm(Codigo *c, int dst, int64_t v) {
    if (v >= INT32_MIN && v <= INT32_MAX) {
        x64_rex(c, 1, 0, 0, dst >= 8);
        codigo8(c, 0xC7);  // mov r/m64, imm32 (con extensión de signo)
        x64_modrm(c, 3, 0, dst & 7);
        codigo32(c, (uint32_t)(int32_t)v);
    } else {
        x64_rex(c, 1, 0, 0, dst >= 8);
        codigo8(c, (uint8_t)(0xB8 + (dst & 7)));
        codigo64(c, (uint64_t)v);
    }
}

static void ar_const_i(Codigo *c, int ireg, int64_t v) { x64_mov_i_imm(c, x64_reg_i(ireg), v); }

static void ar_const_f(Codigo *c, int freg, double v) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);
    x64_rex(c, 1, 0, 0, 0);
    codigo8(c, 0xB8);  // movabs rax, bits
    codigo64(c, bits);
    codigo8(c, 0x66);
    x64_rex(c, 1, freg >= 8, 0, 0);
    codigo8(c, 0x0F);
    codigo8(c, 0x6E);
    x64_modrm(c, 3, freg & 7, 0);  // movq xmm, rax
}

static void x64_addsub_i_imm(Codigo *c, int dst, int64_t k) {
    int resta = k < 0;
    uint64_t m = resta ? (uint64_t)(-k) : (uint64_t)k;
    while (m > 0) {
        uint64_t paso = m > 0x7FFFFFFFull ? 0x7FFFFFFFull : m;
        if (paso <= 127) {
            x64_rex(c, 1, 0, 0, dst >= 8);
            codigo8(c, 0x83);
            x64_modrm(c, 3, resta ? 5 : 0, dst & 7);
            codigo8(c, (uint8_t)paso);
        } else {
            x64_rex(c, 1, 0, 0, dst >= 8);
            codigo8(c, 0x81);
            x64_modrm(c, 3, resta ? 5 : 0, dst & 7);
            codigo32(c, (uint32_t)paso);
        }
        m -= paso;
    }
}

static void ar_sumar_i(Codigo *c, int dst, int64_t k) { x64_addsub_i_imm(c, x64_reg_i(dst), k); }

static void ar_restar_i(Codigo *c, int dst, int64_t k) { x64_addsub_i_imm(c, x64_reg_i(dst), -k); }

static void ar_cmp_i_imm(Codigo *c, int ireg, int64_t v) {
    int r = x64_reg_i(ireg);
    if (v >= -128 && v <= 127) {
        x64_rex(c, 1, 0, 0, r >= 8);
        codigo8(c, 0x83);
        x64_modrm(c, 3, 7, r & 7);
        codigo8(c, (uint8_t)(int8_t)v);
    } else if (v >= INT32_MIN && v <= INT32_MAX) {
        x64_rex(c, 1, 0, 0, r >= 8);
        codigo8(c, 0x81);
        x64_modrm(c, 3, 7, r & 7);
        codigo32(c, (uint32_t)(int32_t)v);
    } else {
        x64_mov_i_imm(c, X_AX, v);
        x64_rex(c, 1, 0, 0, r >= 8);
        codigo8(c, 0x39);  // cmp r, rax
        x64_modrm(c, 3, X_AX, r & 7);
    }
}

static void x64_ss(Codigo *c, uint8_t op, int dst, int src) {
    codigo8(c, 0xF2);
    x64_rex(c, 0, dst >= 8, 0, src >= 8);
    codigo8(c, 0x0F);
    codigo8(c, op);
    x64_modrm(c, 3, dst & 7, src & 7);
}

static void ar_op_f(Codigo *c, int op, int dst, int a, int b) {
    switch (op) {
    case F_ADD: if (dst != a) x64_movsd_rr(c, dst, a); x64_ss(c, 0x58, dst, b); break;
    case F_SUB: if (dst != a) x64_movsd_rr(c, dst, a); x64_ss(c, 0x5C, dst, b); break;
    case F_MUL: if (dst != a) x64_movsd_rr(c, dst, a); x64_ss(c, 0x59, dst, b); break;
    case F_DIV: if (dst != a) x64_movsd_rr(c, dst, a); x64_ss(c, 0x5E, dst, b); break;
    case F_SQRT:
        if (dst != a) x64_movsd_rr(c, dst, a);
        x64_ss(c, 0x51, dst, dst);
        break;
    case F_ABS:
    case F_NEG:
        if (dst != a) x64_movsd_rr(c, dst, a);
        codigo8(c, 0x66);
        x64_rex(c, 1, dst >= 8, 0, 0);
        codigo8(c, 0x0F);
        codigo8(c, 0x7E);
        x64_modrm(c, 3, dst & 7, X_AX);  // movq rax, xmm
        codigo8(c, 0x48);
        codigo8(c, 0x0F);
        codigo8(c, 0xBA);
        codigo8(c, op == F_ABS ? 0xF0 : 0xF8);  // btr/btc rax, 63
        codigo8(c, 63);
        codigo8(c, 0x66);
        x64_rex(c, 1, dst >= 8, 0, 0);
        codigo8(c, 0x0F);
        codigo8(c, 0x6E);
        x64_modrm(c, 3, dst & 7, X_AX);  // movq xmm, rax
        break;
    default:
        break;
    }
}

static void x64_ucomisd(Codigo *c, int a, int b) {
    codigo8(c, 0x66);
    x64_rex(c, 0, a >= 8, 0, b >= 8);
    codigo8(c, 0x0F);
    codigo8(c, 0x2E);
    x64_modrm(c, 3, a & 7, b & 7);
}

static void ar_cmp_f(Codigo *c, int op, int dst, int a, int b) {
    switch (op) {
    case C_EQ:
        x64_ucomisd(c, a, b);
        codigo8(c, 0x0F); codigo8(c, 0x94); codigo8(c, 0xC0);  // sete al
        codigo8(c, 0x0F); codigo8(c, 0x9B); codigo8(c, 0xC1);  // setnp cl
        codigo8(c, 0x20); codigo8(c, 0xC8);                    // and al, cl
        break;
    case C_NE:
        x64_ucomisd(c, a, b);
        codigo8(c, 0x0F); codigo8(c, 0x95); codigo8(c, 0xC0);  // setne al
        codigo8(c, 0x0F); codigo8(c, 0x9A); codigo8(c, 0xC1);  // setp cl
        codigo8(c, 0x08); codigo8(c, 0xC8);                    // or al, cl
        break;
    case C_GT:
        x64_ucomisd(c, a, b);
        codigo8(c, 0x0F); codigo8(c, 0x97); codigo8(c, 0xC0);  // seta al
        break;
    case C_GE:
        x64_ucomisd(c, a, b);
        codigo8(c, 0x0F); codigo8(c, 0x93); codigo8(c, 0xC0);  // setae al
        break;
    case C_LT:
        x64_ucomisd(c, b, a);
        codigo8(c, 0x0F); codigo8(c, 0x97); codigo8(c, 0xC0);
        break;
    case C_LE:
        x64_ucomisd(c, b, a);
        codigo8(c, 0x0F); codigo8(c, 0x93); codigo8(c, 0xC0);
        break;
    default:
        break;
    }
    codigo8(c, 0x0F); codigo8(c, 0xB6); codigo8(c, 0xC0);  // movzx eax, al
    codigo8(c, 0xF2);
    x64_rex(c, 0, dst >= 8, 0, 0);
    codigo8(c, 0x0F);
    codigo8(c, 0x2A);
    x64_modrm(c, 3, dst & 7, X_AX);  // cvtsi2sd xmm, eax
}

static void ar_llamar(Codigo *c, void *fn) {
    x64_rex(c, 1, 0, 0, 0);
    codigo8(c, 0xB8);  // movabs rax, fn
    codigo64(c, (uint64_t)(uintptr_t)fn);
    codigo8(c, 0xFF);
    codigo8(c, 0xD0);  // call rax
}

static void x64_jcc(Codigo *c, uint8_t op, int etiqueta) {
    codigo8(c, 0x0F);
    codigo8(c, op);
    size_t pos = c->n;
    codigo32(c, 0);
    parche_anota(c, pos, PARCHE_X64_REL32, etiqueta);
}

static void ar_salto_si_nan(Codigo *c, int freg, int etiqueta) {
    x64_ucomisd(c, freg, freg);
    x64_jcc(c, 0x8A, etiqueta);  // jp (desordenado)
}

static void ar_salto(Codigo *c, int etiqueta) {
    codigo8(c, 0xE9);
    size_t pos = c->n;
    codigo32(c, 0);
    parche_anota(c, pos, PARCHE_X64_REL32, etiqueta);
}

static void ar_salto_cond(Codigo *c, int cond, int etiqueta) {
    uint8_t op;
    switch (cond) {
    case CC_EQ: op = 0x84; break;
    case CC_NE: op = 0x85; break;
    case CC_LT: op = 0x8C; break;
    case CC_GE: op = 0x8D; break;
    case CC_GT: op = 0x8F; break;
    case CC_LE: op = 0x8E; break;
    default: op = 0x84; break;
    }
    x64_jcc(c, op, etiqueta);
}

static void ar_salto_si_falso(Codigo *c, int freg, int etiqueta) {
    // xorpd xmm2, xmm2 ; ucomisd freg, xmm2 ; je etiqueta ; jp etiqueta
    codigo8(c, 0x66);
    codigo8(c, 0x0F);
    codigo8(c, 0x57);
    x64_modrm(c, 3, F2, F2);
    x64_ucomisd(c, freg, F2);
    x64_jcc(c, 0x84, etiqueta);
    x64_jcc(c, 0x8A, etiqueta);
}

static void ar_bucle_fin(Codigo *c, int desp, int etiqueta) {
    x64_cargar_i(c, X_R13, X_BX, desp);
    x64_addsub_i_imm(c, X_R13, -1);
    x64_guardar_i(c, X_BX, desp, X_R13);
    x64_rex(c, 1, X_R13 >= 8, 0, X_R13 >= 8);
    codigo8(c, 0x85);  // test r13, r13
    x64_modrm(c, 3, X_R13 & 7, X_R13 & 7);
    x64_jcc(c, 0x85, etiqueta);  // jne
}

static void ar_prologo(Codigo *c) {
    codigo8(c, 0x55);                                      // push rbp
    codigo8(c, 0x48); codigo8(c, 0x89); codigo8(c, 0xE5);  // mov rbp, rsp
    codigo8(c, 0x53);                                      // push rbx
    codigo8(c, 0x41); codigo8(c, 0x54);                    // push r12
    codigo8(c, 0x41); codigo8(c, 0x55);                    // push r13
    codigo8(c, 0x41); codigo8(c, 0x56);                    // push r14
    x64_mov_i(c, X_BX, X_DI);                              // mov rbx, rdi
    x64_mov_i(c, X_R12, X_SI);                             // mov r12, rsi
}

static void ar_epilogo(Codigo *c) {
    codigo8(c, 0x41); codigo8(c, 0x5E);  // pop r14
    codigo8(c, 0x41); codigo8(c, 0x5D);  // pop r13
    codigo8(c, 0x41); codigo8(c, 0x5C);  // pop r12
    codigo8(c, 0x5B);                    // pop rbx
    codigo8(c, 0x5D);                    // pop rbp
    codigo8(c, 0xC3);                    // ret
}

static void ar_retorno_prof(Codigo *c) { x64_mov_i(c, X_AX, X_R12); }

static void ar_retorno_error(Codigo *c) { x64_mov_i_imm(c, X_AX, -1); }

static void ar_parchear(Codigo *c, size_t pos, int tipo, int64_t desp) {
    (void)tipo;
    if (c->error) return;  // ya falló la emisión: no se toca el búfer
    int64_t rel = desp - 4;  // el desplazamiento se mide desde el final de la instrucción
    // Si no cabe en 32 bits con signo, el truncado rompería el salto: se aborta.
    if (rel < INT32_MIN || rel > INT32_MAX) {
        c->error = 1;
        return;
    }
    codigo_escribir32(c, pos, (uint32_t)(int32_t)rel);
}

#endif  // JIT_X86_64

// ------------------------------------------------------------------ compilador nativo de SimbPlan
//
// Compila un SimbPlan directamente a instrucciones SSE2 / NEON con todos los
// slots de estado y constantes en registros de coma flotante (sin derramar la
// pila a memoria), salto condicional directo en la salida temprana y detección
// de ciclos de Brent en línea sobre los slots mutables.

#if defined(JIT_NATIVO)

typedef struct {
    int n_regs;
    int reg_of[SIMB_PLAN_MAX];
    int es_hoisted[SIMB_PLAN_MAX];  // constante cargada antes del bucle
    int reg_neg_mask;
    int reg_abs_mask;
    int n_mut;
    int mut_idx[4];
    int mut_stage;
    int cond_es_cmp;
    int cond_ins_idx;
    int cond_op;
    int cond_a_reg, cond_b_reg;
    int es_invariante[16];
    uint8_t vivo[SIMB_PLAN_MAX];
} SimbRegPlan;

static int simb_plan_asignar_regs(const SimbPlan *pl, int avail_regs, SimbRegPlan *rp) {
    memset(rp, 0, sizeof *rp);
    rp->reg_neg_mask = -1;
    rp->reg_abs_mask = -1;
    rp->cond_ins_idx = -1;
    int ns = pl->n_slots;
    int n_ins = pl->n_ins;
    if (ns <= 0 || ns > 16 || n_ins <= 0 || ns + n_ins > SIMB_PLAN_MAX) return 0;

    for (int i = 0; i < ns + n_ins; i++) rp->reg_of[i] = -1;

    // Identifica slots mutables (ni contador ni invariante).
    for (int s = 0; s < ns; s++) {
        if (pl->es_contador[s]) continue;
        if (pl->out_reg[s] == s) {
            rp->es_invariante[s] = 1;
            continue;
        }
        if (rp->n_mut >= 4) return 0;  // demasiados slots mutables para Brent en línea
        rp->mut_idx[rp->n_mut++] = s;
        if (pl->out_reg[s] < ns) rp->mut_stage = 1;
    }

    // Marca instrucciones vivas desde cond_reg y las salidas mutables (descarta iter+1).
    if (pl->cond_reg >= ns) rp->vivo[pl->cond_reg - ns] = 1;
    for (int k = 0; k < rp->n_mut; k++) {
        int out_r = pl->out_reg[rp->mut_idx[k]];
        if (out_r >= ns) rp->vivo[out_r - ns] = 1;
    }
    if (pl->cond_reg < 0) return 0;  // bucle general: se ejecuta en C con Brent exacto
    for (int i = n_ins - 1; i >= 0; i--) {
        if (!rp->vivo[i]) continue;
        const SimbIns *in = &pl->ins[i];
        if (in->op == SIMB_INS_CONST) continue;
        if (in->op == SIMB_INS_SEL || in->op == OP_SIN || in->op == OP_COS ||
            in->op == OP_SQRT || in->op == OP_DIV)
            return 0;  // se ejecuta en C con Brent exacto
        if (in->a >= ns) rp->vivo[in->a - ns] = 1;
        if (in->op != OP_NEG && in->op != OP_ABS && in->b >= ns) rp->vivo[in->b - ns] = 1;
    }

    int usa_neg = 0, usa_abs = 0;
    for (int i = 0; i < n_ins; i++) {
        if (!rp->vivo[i]) continue;
        if (pl->ins[i].op == OP_NEG) usa_neg = 1;
        else if (pl->ins[i].op == OP_ABS) usa_abs = 1;
    }

    // Detecta si la condición viene directamente de una comparación.
    if (pl->cond_reg >= ns) {
        int ci = pl->cond_reg - ns;
        uint8_t cop = pl->ins[ci].op;
        if (cop == OP_LT || cop == OP_LE || cop == OP_GT || cop == OP_GE ||
            cop == OP_EQ || cop == OP_NE) {
            rp->cond_es_cmp = 1;
            rp->cond_ins_idx = ci;
            rp->cond_op = cop;
        }
    }

    // Calcula último uso de cada instrucción temporal (los slots y constantes son permanentes).
    int last_use[SIMB_PLAN_MAX];
    for (int i = 0; i < ns + n_ins; i++) last_use[i] = -1;
    for (int i = 0; i < n_ins; i++) {
        if (!rp->vivo[i]) continue;
        const SimbIns *in = &pl->ins[i];
        if (in->op == SIMB_INS_CONST) continue;
        if (in->a >= ns) last_use[in->a] = i;
        if (in->op != OP_NEG && in->op != OP_ABS && in->b >= ns) last_use[in->b] = i;
    }
    if (pl->cond_reg >= ns) last_use[pl->cond_reg] = n_ins;
    if (rp->cond_es_cmp) {
        const SimbIns *ci = &pl->ins[rp->cond_ins_idx];
        if (ci->a >= ns) last_use[ci->a] = n_ins;
        if (ci->b >= ns) last_use[ci->b] = n_ins;
    }
    for (int k = 0; k < rp->n_mut; k++) {
        int out_r = pl->out_reg[rp->mut_idx[k]];
        if (out_r >= ns) last_use[out_r] = n_ins + 1;
    }

    // Asigna registros permanentes: slots no-contador, máscaras y constantes.
    uint32_t ocupado = 0;
    int prox = 0;
    for (int s = 0; s < ns; s++) {
        if (pl->es_contador[s]) continue;
        if (prox >= avail_regs) return 0;
        rp->reg_of[s] = prox;
        ocupado |= (1u << prox);
        prox++;
    }
    if (usa_neg) {
        if (prox >= avail_regs) return 0;
        rp->reg_neg_mask = prox;
        ocupado |= (1u << prox);
        prox++;
    }
    if (usa_abs) {
        if (prox >= avail_regs) return 0;
        rp->reg_abs_mask = prox;
        ocupado |= (1u << prox);
        prox++;
    }
    for (int i = 0; i < n_ins; i++) {
        if (!rp->vivo[i] || pl->ins[i].op != SIMB_INS_CONST) continue;
        if (prox >= avail_regs) return 0;
        rp->reg_of[ns + i] = prox;
        rp->es_hoisted[ns + i] = 1;
        ocupado |= (1u << prox);
        prox++;
    }

    // Asigna registros temporales reutilizando los que mueren.
    uint32_t perm = ocupado;
    for (int i = 0; i < n_ins; i++) {
        if (!rp->vivo[i]) continue;
        const SimbIns *in = &pl->ins[i];
        if (in->op == SIMB_INS_CONST) continue;
        int ra = rp->reg_of[in->a];
        int rb = (in->op != OP_NEG && in->op != OP_ABS) ? rp->reg_of[in->b] : -1;
        if (ra < 0 || (in->op != OP_NEG && in->op != OP_ABS && rb < 0)) return 0;

        if (i == rp->cond_ins_idx && last_use[ns + i] == n_ins) {
            rp->cond_a_reg = ra;
            rp->cond_b_reg = rb;
            // Libera los operandos que mueren aquí.
            if (in->a >= ns && last_use[in->a] == i && !(perm & (1u << ra)))
                ocupado &= ~(1u << ra);
            if (in->op != OP_NEG && in->op != OP_ABS && in->b >= ns &&
                last_use[in->b] == i && !(perm & (1u << rb)))
                ocupado &= ~(1u << rb);
            continue;
        }

        // Busca un registro libre (preferiblemente reutilizando ra si muere).
        int dst = -1;
        if (in->a >= ns && last_use[in->a] == i && !(perm & (1u << ra))) {
            dst = ra;
        } else {
            for (int r = 0; r < avail_regs; r++) {
                if (!(ocupado & (1u << r))) { dst = r; break; }
            }
        }
        if (dst < 0) return 0;
        rp->reg_of[ns + i] = dst;
        ocupado |= (1u << dst);
        if (i == rp->cond_ins_idx) {
            rp->cond_a_reg = ra;
            rp->cond_b_reg = rb;
        }

        // Libera operandos temporales muertos.
        if (in->a >= ns && last_use[in->a] == i && ra != dst && !(perm & (1u << ra)))
            ocupado &= ~(1u << ra);
        if (in->op != OP_NEG && in->op != OP_ABS && in->b >= ns &&
            last_use[in->b] == i && rb != dst && !(perm & (1u << rb)))
            ocupado &= ~(1u << rb);
    }

    // Evita pisar una salida mutable todavía no escrita si no hay etapa intermedia.
    if (!rp->mut_stage) {
        for (int k = 0; k < rp->n_mut; k++) {
            int r_dst = rp->reg_of[rp->mut_idx[k]];
            for (int j = k + 1; j < rp->n_mut; j++) {
                int r_src = rp->reg_of[pl->out_reg[rp->mut_idx[j]]];
                if (r_src == r_dst) {
                    rp->mut_stage = 1;
                    break;
                }
            }
        }
    }
    rp->n_regs = avail_regs;
    return 1;
}

#if defined(JIT_X86_64)

static void x64_rsp_mem_op(Codigo *c, int xmm, int cargar, int32_t disp) {
    codigo8(c, 0xF2);
    x64_rex(c, 0, xmm >= 8, 0, 0);
    codigo8(c, 0x0F);
    codigo8(c, cargar ? 0x10 : 0x11);
    int mod = (disp >= -128 && disp <= 127) ? 1 : 2;
    x64_modrm(c, mod, xmm & 7, 4);
    codigo8(c, 0x24);  // SIB: base rsp, sin índice
    if (mod == 1) codigo8(c, (uint8_t)(int8_t)disp);
    else codigo32(c, (uint32_t)disp);
}

static void x64_i_rsp(Codigo *c, int ireg, int cargar, int32_t disp) {
    x64_rex(c, 1, ireg >= 8, 0, 0);
    codigo8(c, cargar ? 0x8B : 0x89);
    int mod = (disp >= -128 && disp <= 127) ? 1 : 2;
    x64_modrm(c, mod, ireg & 7, 4);
    codigo8(c, 0x24);
    if (mod == 1) codigo8(c, (uint8_t)(int8_t)disp);
    else codigo32(c, (uint32_t)disp);
}

static void x64_cmp_i_rsp(Codigo *c, int ireg, int32_t disp) {
    x64_rex(c, 1, ireg >= 8, 0, 0);
    codigo8(c, 0x3B);  // cmp ireg, [rsp+disp]
    int mod = (disp >= -128 && disp <= 127) ? 1 : 2;
    x64_modrm(c, mod, ireg & 7, 4);
    codigo8(c, 0x24);
    if (mod == 1) codigo8(c, (uint8_t)(int8_t)disp);
    else codigo32(c, (uint32_t)disp);
}

static void x64_movq_gpr_xmm(Codigo *c, int gpr, int xmm) {
    codigo8(c, 0x66);
    x64_rex(c, 1, xmm >= 8, 0, gpr >= 8);
    codigo8(c, 0x0F);
    codigo8(c, 0x7E);
    x64_modrm(c, 3, xmm & 7, gpr & 7);
}

static void x64_pd_rr(Codigo *c, uint8_t op, int dst, int src) {
    codigo8(c, 0x66);
    x64_rex(c, 0, dst >= 8, 0, src >= 8);
    codigo8(c, 0x0F);
    codigo8(c, op);
    x64_modrm(c, 3, dst & 7, src & 7);
}

static void x64_cmp_salir(Codigo *c, int op, int ra, int rb, int l_fin) {
    switch (op) {
    case OP_LT: x64_ucomisd(c, rb, ra); x64_jcc(c, 0x86, l_fin); break;  // jbe
    case OP_LE: x64_ucomisd(c, rb, ra); x64_jcc(c, 0x82, l_fin); break;  // jb
    case OP_GT: x64_ucomisd(c, ra, rb); x64_jcc(c, 0x86, l_fin); break;  // jbe
    case OP_GE: x64_ucomisd(c, ra, rb); x64_jcc(c, 0x82, l_fin); break;  // jb
    case OP_EQ:
        x64_ucomisd(c, ra, rb);
        x64_jcc(c, 0x85, l_fin);  // jne
        x64_jcc(c, 0x8A, l_fin);  // jp
        break;
    case OP_NE: {
        int l_ok = etiqueta_nueva(c);
        x64_ucomisd(c, ra, rb);
        x64_jcc(c, 0x8A, l_ok);   // jp -> NaN != NaN -> verdadero
        x64_jcc(c, 0x84, l_fin);  // je -> iguales -> falso
        etiqueta_marca(c, l_ok);
        break;
    }
    default: break;
    }
}

static JitFunc *generar_simb_plan_nativo(const SimbPlan *pl, int reps) {
    SimbRegPlan rp;
    if (!simb_plan_asignar_regs(pl, 14, &rp)) return NULL;  // xmm14, xmm15 rascadores
    const int SCR = 14, SCR2 = 15;
    int ns = pl->n_slots;
    Codigo c;
    memset(&c, 0, sizeof c);
    int l_err = etiqueta_nueva(&c);
    int l_ini = etiqueta_nueva(&c);
    int l_fin = etiqueta_nueva(&c);
    int l_ret = etiqueta_nueva(&c);

    // Prólogo: [rsp+0..31]=snap, [rsp+32]=snap_len, [rsp+40]=snap_step,
    //          [rsp+48]=prof, [rsp+64..95]=stage
    ar_prologo(&c);
    codigo8(&c, 0x48); codigo8(&c, 0x83); codigo8(&c, 0xEC); codigo8(&c, 96);  // sub rsp, 96
    x64_i_rsp(&c, X_R12, 0, 48);  // guarda prof
    ar_cmp_i_imm(&c, I_SP, ns);
    ar_salto_cond(&c, CC_LT, l_err);

    // rbx = pila + (prof - ns) * 8
    x64_mov_i(&c, X_AX, X_R12);
    x64_addsub_i_imm(&c, X_AX, -ns);
    codigo8(&c, 0x48); codigo8(&c, 0xC1); codigo8(&c, 0xE0); codigo8(&c, 3);  // shl rax, 3
    codigo8(&c, 0x48); codigo8(&c, 0x01); codigo8(&c, 0xC3);  // add rbx, rax

    // Carga slots iniciales (excepto contadores).
    for (int s = 0; s < ns; s++) {
        if (pl->es_contador[s]) continue;
        ar_cargar_f(&c, rp.reg_of[s], DIR_BASE, X_BX, s * 8);
    }
    // Constantes y máscaras fuera del bucle.
    if (rp.reg_neg_mask >= 0) {
        uint64_t m = 0x8000000000000000ull;
        double dm;
        memcpy(&dm, &m, sizeof dm);
        ar_const_f(&c, rp.reg_neg_mask, dm);
    }
    if (rp.reg_abs_mask >= 0) {
        uint64_t m = 0x7FFFFFFFFFFFFFFFull;
        double dm;
        memcpy(&dm, &m, sizeof dm);
        ar_const_f(&c, rp.reg_abs_mask, dm);
    }
    for (int i = 0; i < pl->n_ins; i++) {
        if (rp.es_hoisted[ns + i]) ar_const_f(&c, rp.reg_of[ns + i], pl->ins[i].val);
    }

    // Estado del bucle y Brent: r12=iter, r13=reps, r14=ciclo_hallado.
    x64_mov_i_imm(&c, X_R12, 0);
    x64_mov_i_imm(&c, X_R13, reps);
    x64_mov_i_imm(&c, X_R14, 0);
    if (rp.n_mut > 0) {
        for (int k = 0; k < rp.n_mut; k++) {
            x64_movq_gpr_xmm(&c, X_AX, rp.reg_of[rp.mut_idx[k]]);
            x64_i_rsp(&c, X_AX, 0, k * 8);
        }
        x64_mov_i_imm(&c, X_AX, 1);
        x64_i_rsp(&c, X_AX, 0, 32);  // snap_len = 1
        x64_mov_i_imm(&c, X_AX, 0);
        x64_i_rsp(&c, X_AX, 0, 40);  // snap_step = 0
    }
    if (reps <= 0) ar_salto(&c, l_fin);

    etiqueta_marca(&c, l_ini);
    for (int i = 0; i < pl->n_ins; i++) {
        if (!rp.vivo[i]) continue;
        const SimbIns *in = &pl->ins[i];
        if (in->op == SIMB_INS_CONST) continue;
        if (i == rp.cond_ins_idx && rp.reg_of[ns + i] < 0) continue;
        int dst = rp.reg_of[ns + i];
        int ra = rp.reg_of[in->a];
        int rb = (in->op != OP_NEG && in->op != OP_ABS) ? rp.reg_of[in->b] : -1;
        switch (in->op) {
        case OP_ADD: ar_op_f(&c, F_ADD, dst, ra, rb); break;
        case OP_SUB: ar_op_f(&c, F_SUB, dst, ra, rb); break;
        case OP_MUL: ar_op_f(&c, F_MUL, dst, ra, rb); break;
        case OP_NEG:
            if (dst != ra) x64_movsd_rr(&c, dst, ra);
            x64_pd_rr(&c, 0x57, dst, rp.reg_neg_mask);  // xorpd
            break;
        case OP_ABS:
            if (dst != ra) x64_movsd_rr(&c, dst, ra);
            x64_pd_rr(&c, 0x54, dst, rp.reg_abs_mask);  // andpd
            break;
        case OP_LT: ar_cmp_f(&c, C_LT, dst, ra, rb); break;
        case OP_LE: ar_cmp_f(&c, C_LE, dst, ra, rb); break;
        case OP_GT: ar_cmp_f(&c, C_GT, dst, ra, rb); break;
        case OP_GE: ar_cmp_f(&c, C_GE, dst, ra, rb); break;
        case OP_EQ: ar_cmp_f(&c, C_EQ, dst, ra, rb); break;
        case OP_NE: ar_cmp_f(&c, C_NE, dst, ra, rb); break;
        default: codigo_libre(&c); return NULL;
        }
    }

    // Salida temprana por condición.
    if (rp.cond_es_cmp) {
        x64_cmp_salir(&c, rp.cond_op, rp.cond_a_reg, rp.cond_b_reg, l_fin);
    } else {
        ar_salto_si_falso(&c, rp.reg_of[pl->cond_reg], l_fin);
    }

    // Actualiza slots mutables.
    if (rp.mut_stage) {
        for (int k = 0; k < rp.n_mut; k++)
            x64_rsp_mem_op(&c, rp.reg_of[pl->out_reg[rp.mut_idx[k]]], 0, 64 + k * 8);
        for (int k = 0; k < rp.n_mut; k++)
            x64_rsp_mem_op(&c, rp.reg_of[rp.mut_idx[k]], 1, 64 + k * 8);
    } else {
        for (int k = 0; k < rp.n_mut; k++)
            x64_movsd_rr(&c, rp.reg_of[rp.mut_idx[k]], rp.reg_of[pl->out_reg[rp.mut_idx[k]]]);
    }

    // iter++ ; if (iter >= reps) break;
    x64_addsub_i_imm(&c, X_R12, 1);
    x64_rex(&c, 1, X_R13 >= 8, 0, X_R12 >= 8);
    codigo8(&c, 0x39);  // cmp r12, r13
    x64_modrm(&c, 3, X_R13 & 7, X_R12 & 7);
    x64_jcc(&c, 0x8D, l_fin);  // jge

    // Detección de ciclos de Brent en línea.
    if (rp.n_mut > 0) {
        int l_no_eq = etiqueta_nueva(&c);
        int l_no_snap = etiqueta_nueva(&c);
        codigo8(&c, 0x4D); codigo8(&c, 0x85); codigo8(&c, 0xF6);  // test r14, r14
        x64_jcc(&c, 0x85, l_ini);  // jnz -> ciclo ya hallado
        for (int k = 0; k < rp.n_mut; k++) {
            x64_movq_gpr_xmm(&c, X_AX, rp.reg_of[rp.mut_idx[k]]);
            x64_cmp_i_rsp(&c, X_AX, k * 8);
            x64_jcc(&c, 0x85, l_no_eq);  // jne
        }
        // Ciclo hallado: periodo = snap_step + 1; rem = (reps - iter) % periodo; iter = reps - rem.
        x64_i_rsp(&c, X_CX, 1, 40);
        x64_addsub_i_imm(&c, X_CX, 1);
        x64_mov_i(&c, X_AX, X_R13);
        codigo8(&c, 0x4C); codigo8(&c, 0x29); codigo8(&c, 0xE0);  // sub rax, r12
        codigo8(&c, 0x48); codigo8(&c, 0x31); codigo8(&c, 0xD2);  // xor rdx, rdx
        codigo8(&c, 0x48); codigo8(&c, 0xF7); codigo8(&c, 0xF1);  // div rcx (rdx = rem)
        x64_mov_i(&c, X_R12, X_R13);
        codigo8(&c, 0x49); codigo8(&c, 0x29); codigo8(&c, 0xD4);  // sub r12, rdx
        x64_mov_i_imm(&c, X_R14, 1);
        x64_rex(&c, 1, X_R13 >= 8, 0, X_R12 >= 8);
        codigo8(&c, 0x39);
        x64_modrm(&c, 3, X_R13 & 7, X_R12 & 7);
        x64_jcc(&c, 0x8D, l_fin);  // jge -> rem == 0
        ar_salto(&c, l_ini);

        etiqueta_marca(&c, l_no_eq);
        x64_i_rsp(&c, X_AX, 1, 40);  // snap_step
        x64_addsub_i_imm(&c, X_AX, 1);
        x64_i_rsp(&c, X_AX, 0, 40);
        x64_cmp_i_rsp(&c, X_AX, 32);  // cmp snap_step, snap_len
        x64_jcc(&c, 0x8C, l_no_snap);  // jl
        for (int k = 0; k < rp.n_mut; k++) {
            x64_movq_gpr_xmm(&c, X_AX, rp.reg_of[rp.mut_idx[k]]);
            x64_i_rsp(&c, X_AX, 0, k * 8);
        }
        x64_mov_i_imm(&c, X_AX, 0);
        x64_i_rsp(&c, X_AX, 0, 40);  // snap_step = 0
        x64_i_rsp(&c, X_AX, 1, 32);  // snap_len
        ar_cmp_i_imm(&c, I_RET, 1024);
        x64_jcc(&c, 0x8D, l_no_snap);  // jge
        codigo8(&c, 0x48); codigo8(&c, 0xD1); codigo8(&c, 0xE0);  // shl rax, 1
        x64_i_rsp(&c, X_AX, 0, 32);
        etiqueta_marca(&c, l_no_snap);
    }
    ar_salto(&c, l_ini);

    etiqueta_marca(&c, l_fin);
    for (int s = 0; s < ns; s++) {
        if (pl->es_contador[s]) {
            codigo8(&c, 0xF2);
            x64_rex(&c, 1, SCR >= 8, 0, X_R12 >= 8);
            codigo8(&c, 0x0F);
            codigo8(&c, 0x2A);
            x64_modrm(&c, 3, SCR & 7, X_R12 & 7);  // cvtsi2sd xmm14, r12
            if (pl->delta_contador[s] != 1.0) {
                ar_const_f(&c, SCR2, pl->delta_contador[s]);
                x64_ss(&c, 0x59, SCR, SCR2);  // mulsd xmm14, xmm15
            }
            ar_cargar_f(&c, SCR2, DIR_BASE, X_BX, s * 8);
            x64_ss(&c, 0x58, SCR, SCR2);  // addsd xmm14, [rbx+s*8]
            ar_guardar_f(&c, DIR_BASE, X_BX, s * 8, SCR);
        } else if (!rp.es_invariante[s]) {
            ar_guardar_f(&c, DIR_BASE, X_BX, s * 8, rp.reg_of[s]);
        }
    }
    x64_i_rsp(&c, X_AX, 1, 48);  // devuelve prof
    ar_salto(&c, l_ret);

    etiqueta_marca(&c, l_err);
    ar_retorno_error(&c);
    etiqueta_marca(&c, l_ret);
    codigo8(&c, 0x48); codigo8(&c, 0x83); codigo8(&c, 0xC4); codigo8(&c, 96);  // add rsp, 96
    ar_epilogo(&c);
    parches_resolver(&c);
    if (c.error || c.n == 0) {
        codigo_libre(&c);
        return NULL;
    }
    size_t tam = (c.n + 15) & ~(size_t)15;
    void *mem = memoria_ejecutable(tam);
    if (!mem) {
        codigo_libre(&c);
        return NULL;
    }
    escribir_codigo(mem, c.datos, c.n);
    JitFunc *f = a_calloc(1, sizeof *f);
    if (!f) {
        munmap(mem, tam);
        codigo_libre(&c);
        return NULL;
    }
    f->fn = (FnNativa)mem;
    f->memoria = mem;
    f->tam = tam;
    f->bucles = 1;
    codigo_libre(&c);
    return f;
}

#elif defined(JIT_ARM64)

static inline int arm_d(int r) { return r < 8 ? r : r + 8; }  // evita d8..d15 (callee-saved en AAPCS64)

static void arm_ldr_sp(Codigo *c, int gpr, int disp) {
    uint32_t imm = ((uint32_t)(disp / 8) & 0xFFFu) << 10;
    arm(c, 0xF94003E0u | imm | (uint32_t)gpr);  // ldr xgpr, [sp, #disp]
}

static void arm_str_sp(Codigo *c, int gpr, int disp) {
    uint32_t imm = ((uint32_t)(disp / 8) & 0xFFFu) << 10;
    arm(c, 0xF90003E0u | imm | (uint32_t)gpr);  // str xgpr, [sp, #disp]
}

static void arm_ldr_f_sp(Codigo *c, int dreg, int disp) {
    uint32_t imm = ((uint32_t)(disp / 8) & 0xFFFu) << 10;
    arm(c, 0xFD4003E0u | imm | (uint32_t)dreg);
}

static void arm_str_f_sp(Codigo *c, int dreg, int disp) {
    uint32_t imm = ((uint32_t)(disp / 8) & 0xFFFu) << 10;
    arm(c, 0xFD0003E0u | imm | (uint32_t)dreg);
}

static void arm_fmov_x_d(Codigo *c, int gpr, int dreg) {
    arm(c, 0x9E660000u | ((uint32_t)dreg << 5) | (uint32_t)gpr);  // fmov x, d
}

static void arm_cmp_salir(Codigo *c, int op, int ra, int rb, int l_fin) {
    switch (op) {
    case OP_LT:
        arm(c, 0x1E602000u | ((uint32_t)ra << 16) | ((uint32_t)rb << 5));  // fcmp db, da
        arm_salto_bruto(c, 0x54000000u | 13u, PARCHE_ARM_COND, l_fin);     // b.le (incl. NaN)
        break;
    case OP_LE:
        arm(c, 0x1E602000u | ((uint32_t)ra << 16) | ((uint32_t)rb << 5));
        arm_salto_bruto(c, 0x54000000u | 11u, PARCHE_ARM_COND, l_fin);     // b.lt (incl. NaN)
        break;
    case OP_GT:
        arm(c, 0x1E602000u | ((uint32_t)rb << 16) | ((uint32_t)ra << 5));
        arm_salto_bruto(c, 0x54000000u | 13u, PARCHE_ARM_COND, l_fin);
        break;
    case OP_GE:
        arm(c, 0x1E602000u | ((uint32_t)rb << 16) | ((uint32_t)ra << 5));
        arm_salto_bruto(c, 0x54000000u | 11u, PARCHE_ARM_COND, l_fin);
        break;
    case OP_EQ:
        arm(c, 0x1E602000u | ((uint32_t)rb << 16) | ((uint32_t)ra << 5));
        arm_salto_bruto(c, 0x54000000u | 1u, PARCHE_ARM_COND, l_fin);      // b.ne (incl. NaN)
        break;
    case OP_NE:
        arm(c, 0x1E602000u | ((uint32_t)rb << 16) | ((uint32_t)ra << 5));
        arm_salto_bruto(c, 0x54000000u | 0u, PARCHE_ARM_COND, l_fin);      // b.eq
        break;
    default: break;
    }
}

static JitFunc *generar_simb_plan_nativo(const SimbPlan *pl, int reps) {
    SimbRegPlan rp;
    if (!simb_plan_asignar_regs(pl, 22, &rp)) return NULL;  // d0..d7, d16..d29 (caller-saved); d30, d31 rascadores
    const int SCR = 30, SCR2 = 31;
    int ns = pl->n_slots;
    for (int i = 0; i < ns + pl->n_ins; i++)
        if (rp.reg_of[i] >= 0) rp.reg_of[i] = arm_d(rp.reg_of[i]);
    if (rp.cond_es_cmp) {
        rp.cond_a_reg = arm_d(rp.cond_a_reg);
        rp.cond_b_reg = arm_d(rp.cond_b_reg);
    }
    Codigo c;
    memset(&c, 0, sizeof c);
    int l_err = etiqueta_nueva(&c);
    int l_ini = etiqueta_nueva(&c);
    int l_fin = etiqueta_nueva(&c);
    int l_ret = etiqueta_nueva(&c);

    ar_prologo(&c);
    arm(&c, 0xD10183FFu);  // sub sp, sp, #96
    arm_str_sp(&c, X_SP, 48);  // guarda prof
    ar_cmp_i_imm(&c, I_SP, ns);
    ar_salto_cond(&c, CC_LT, l_err);

    // x19 = pila + (prof - ns) * 8
    arm(&c, 0xD1000000u | ((uint32_t)ns << 10) | ((uint32_t)X_SP << 5) | (uint32_t)X_RASCADOR);  // sub x16, x20, #ns
    arm(&c, 0x8B000C00u | ((uint32_t)X_RASCADOR << 16) | ((uint32_t)X_BASE << 5) | (uint32_t)X_BASE);  // add x19, x19, x16, lsl #3

    for (int s = 0; s < ns; s++) {
        if (pl->es_contador[s]) continue;
        ar_cargar_f(&c, rp.reg_of[s], DIR_BASE, I_BASE, s * 8);
    }
    for (int i = 0; i < pl->n_ins; i++) {
        if (rp.es_hoisted[ns + i]) ar_const_f(&c, rp.reg_of[ns + i], pl->ins[i].val);
    }

    // x20=iter, x21=reps, x22=ciclo_hallado
    ar_const_i(&c, I_SP, 0);
    ar_const_i(&c, I_TMP, reps);
    ar_const_i(&c, I_TMP2, 0);
    if (rp.n_mut > 0) {
        for (int k = 0; k < rp.n_mut; k++) {
            arm_fmov_x_d(&c, X_RASCADOR, rp.reg_of[rp.mut_idx[k]]);
            arm_str_sp(&c, X_RASCADOR, k * 8);
        }
        arm_mov_ancho(&c, X_RASCADOR, 1);
        arm_str_sp(&c, X_RASCADOR, 32);  // snap_len = 1
        arm_mov_ancho(&c, X_RASCADOR, 0);
        arm_str_sp(&c, X_RASCADOR, 40);  // snap_step = 0
    }
    if (reps <= 0) ar_salto(&c, l_fin);

    etiqueta_marca(&c, l_ini);
    for (int i = 0; i < pl->n_ins; i++) {
        if (!rp.vivo[i]) continue;
        const SimbIns *in = &pl->ins[i];
        if (in->op == SIMB_INS_CONST) continue;
        if (i == rp.cond_ins_idx && rp.reg_of[ns + i] < 0) continue;
        int dst = rp.reg_of[ns + i];
        int ra = rp.reg_of[in->a];
        int rb = (in->op != OP_NEG && in->op != OP_ABS) ? rp.reg_of[in->b] : -1;
        switch (in->op) {
        case OP_ADD: ar_op_f(&c, F_ADD, dst, ra, rb); break;
        case OP_SUB: ar_op_f(&c, F_SUB, dst, ra, rb); break;
        case OP_MUL: ar_op_f(&c, F_MUL, dst, ra, rb); break;
        case OP_NEG: ar_op_f(&c, F_NEG, dst, ra, ra); break;
        case OP_ABS: ar_op_f(&c, F_ABS, dst, ra, ra); break;
        case OP_LT: ar_cmp_f(&c, C_LT, dst, ra, rb); break;
        case OP_LE: ar_cmp_f(&c, C_LE, dst, ra, rb); break;
        case OP_GT: ar_cmp_f(&c, C_GT, dst, ra, rb); break;
        case OP_GE: ar_cmp_f(&c, C_GE, dst, ra, rb); break;
        case OP_EQ: ar_cmp_f(&c, C_EQ, dst, ra, rb); break;
        case OP_NE: ar_cmp_f(&c, C_NE, dst, ra, rb); break;
        default: codigo_libre(&c); return NULL;
        }
    }

    if (rp.cond_es_cmp) {
        arm_cmp_salir(&c, rp.cond_op, rp.cond_a_reg, rp.cond_b_reg, l_fin);
    } else {
        ar_salto_si_falso(&c, rp.reg_of[pl->cond_reg], l_fin);
    }

    if (rp.mut_stage) {
        for (int k = 0; k < rp.n_mut; k++)
            arm_str_f_sp(&c, rp.reg_of[pl->out_reg[rp.mut_idx[k]]], 64 + k * 8);
        for (int k = 0; k < rp.n_mut; k++)
            arm_ldr_f_sp(&c, rp.reg_of[rp.mut_idx[k]], 64 + k * 8);
    } else {
        for (int k = 0; k < rp.n_mut; k++)
            ar_mover_f(&c, rp.reg_of[rp.mut_idx[k]], rp.reg_of[pl->out_reg[rp.mut_idx[k]]]);
    }

    // iter++ ; if (iter >= reps) break;
    arm(&c, 0x91000400u | ((uint32_t)X_SP << 5) | (uint32_t)X_SP);
    arm(&c, 0xEB00001Fu | ((uint32_t)X_TMP << 16) | ((uint32_t)X_SP << 5));
    ar_salto_cond(&c, CC_GE, l_fin);

    if (rp.n_mut > 0) {
        int l_no_eq = etiqueta_nueva(&c);
        int l_no_snap = etiqueta_nueva(&c);
        arm_salto_bruto(&c, 0xB5000000u | (uint32_t)X_TMP2, PARCHE_ARM_CBNZ, l_ini);  // cbnz x22, l_ini
        for (int k = 0; k < rp.n_mut; k++) {
            arm_fmov_x_d(&c, X_RASCADOR, rp.reg_of[rp.mut_idx[k]]);
            arm_ldr_sp(&c, 17, k * 8);  // x17
            arm(&c, 0xEB11001Fu | ((uint32_t)X_RASCADOR << 5));  // cmp x16, x17
            ar_salto_cond(&c, CC_NE, l_no_eq);
        }
        // periodo = snap_step + 1 (x17); rem = (reps - iter) % periodo; iter = reps - rem
        arm_ldr_sp(&c, 17, 40);
        arm(&c, 0x91000631u);  // add x17, x17, #1
        arm(&c, 0xCB000000u | ((uint32_t)X_SP << 16) | ((uint32_t)X_TMP << 5) | (uint32_t)X_RASCADOR);  // sub x16, x21, x20
        arm(&c, 0x9AD10A09u);  // udiv x9, x16, x17
        arm(&c, 0x9B11C130u);  // msub x16, x9, x17, x16 (rem)
        arm(&c, 0xCB000000u | ((uint32_t)X_RASCADOR << 16) | ((uint32_t)X_TMP << 5) | (uint32_t)X_SP);  // sub x20, x21, x16
        ar_const_i(&c, I_TMP2, 1);
        arm(&c, 0xEB00001Fu | ((uint32_t)X_TMP << 16) | ((uint32_t)X_SP << 5));
        ar_salto_cond(&c, CC_GE, l_fin);
        ar_salto(&c, l_ini);

        etiqueta_marca(&c, l_no_eq);
        arm_ldr_sp(&c, X_RASCADOR, 40);
        arm(&c, 0x91000610u);  // add x16, x16, #1
        arm_str_sp(&c, X_RASCADOR, 40);
        arm_ldr_sp(&c, 17, 32);  // snap_len
        arm(&c, 0xEB11021Fu);    // cmp x16, x17
        ar_salto_cond(&c, CC_LT, l_no_snap);
        for (int k = 0; k < rp.n_mut; k++) {
            arm_fmov_x_d(&c, X_RASCADOR, rp.reg_of[rp.mut_idx[k]]);
            arm_str_sp(&c, X_RASCADOR, k * 8);
        }
        arm_mov_ancho(&c, X_RASCADOR, 0);
        arm_str_sp(&c, X_RASCADOR, 40);
        arm_ldr_sp(&c, X_RASCADOR, 32);
        arm(&c, 0xF110021Fu);  // cmp x16, #1024
        ar_salto_cond(&c, CC_GE, l_no_snap);
        arm(&c, 0xD37FFA10u);  // lsl x16, x16, #1 (ubfm x16, x16, #63, #62)
        arm_str_sp(&c, X_RASCADOR, 32);
        etiqueta_marca(&c, l_no_snap);
    }
    ar_salto(&c, l_ini);

    etiqueta_marca(&c, l_fin);
    for (int s = 0; s < ns; s++) {
        if (pl->es_contador[s]) {
            arm(&c, 0x9E620000u | ((uint32_t)X_SP << 5) | (uint32_t)SCR);  // scvtf d30, x20
            if (pl->delta_contador[s] != 1.0) {
                ar_const_f(&c, SCR2, pl->delta_contador[s]);
                ar_op_f(&c, F_MUL, SCR, SCR, SCR2);
            }
            ar_cargar_f(&c, SCR2, DIR_BASE, I_BASE, s * 8);
            ar_op_f(&c, F_ADD, SCR, SCR, SCR2);
            ar_guardar_f(&c, DIR_BASE, I_BASE, s * 8, SCR);
        } else if (!rp.es_invariante[s]) {
            ar_guardar_f(&c, DIR_BASE, I_BASE, s * 8, rp.reg_of[s]);
        }
    }
    arm_ldr_sp(&c, 0, 48);  // devuelve prof en x0
    ar_salto(&c, l_ret);

    etiqueta_marca(&c, l_err);
    ar_retorno_error(&c);
    etiqueta_marca(&c, l_ret);
    arm(&c, 0x910183FFu);  // add sp, sp, #96
    ar_epilogo(&c);
    parches_resolver(&c);
    if (c.error || c.n == 0) {
        codigo_libre(&c);
        return NULL;
    }
    size_t tam = (c.n + 15) & ~(size_t)15;
    void *mem = memoria_ejecutable(tam);
    if (!mem) {
        codigo_libre(&c);
        return NULL;
    }
    escribir_codigo(mem, c.datos, c.n);
    JitFunc *f = a_calloc(1, sizeof *f);
    if (!f) {
        munmap(mem, tam);
        codigo_libre(&c);
        return NULL;
    }
    f->fn = (FnNativa)mem;
    f->memoria = mem;
    f->tam = tam;
    f->bucles = 1;
    codigo_libre(&c);
    return f;
}

#endif  // JIT_X86_64 / JIT_ARM64
#endif  // JIT_NATIVO

// ------------------------------------------------------------------ memoria ejecutable

#if defined(JIT_NATIVO)

static void *memoria_ejecutable(size_t tam) {
#if defined(JIT_ARM64) && defined(__APPLE__)
    void *p = mmap(NULL, tam, PROT_READ | PROT_WRITE | PROT_EXEC,
                  MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
#else
    void *p = mmap(NULL, tam, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
#endif
    return p == MAP_FAILED ? NULL : p;
}

static void escribir_codigo(void *dst, const uint8_t *src, size_t n) {
#if defined(JIT_ARM64) && defined(__APPLE__)
    int protege = pthread_jit_write_protect_supported_np();
    if (protege) pthread_jit_write_protect_np(0);
    memcpy(dst, src, n);
    sys_icache_invalidate(dst, n);
    if (protege) pthread_jit_write_protect_np(1);
#else
    memcpy(dst, src, n);
#if defined(JIT_ARM64)
    __builtin___clear_cache((char *)dst, (char *)dst + n);
#endif
    {
        int r = mprotect(dst, n, PROT_READ | PROT_EXEC);
        (void)r;
    }
#endif
}

#endif  // JIT_NATIVO

// ------------------------------------------------------------------ API pública

int jit_disponible(void) {
#ifdef JIT_NATIVO
    return 1;
#else
    return 0;
#endif
}

#if defined(JIT_NATIVO)

// ------------------------------------------------------------------ rondas modulares
//
// Reconoce secuencias lineales de rondas (x, y) -> (y, (x + y^2 + k_r) mod P)
// con claves distintas k_r y módulo constante P, tolerando reordenaciones de
// pila (dup, 0 index, 1 copy, exch, roll) y conmutatividad (add, mul, neg).

typedef struct {
    int64_t cx, cy, cyy, c;
    uint8_t is_xor;  // 1 si representa x ^ (cyy*y^2 + cy*y + c)
} RElem;

static inline RElem re_const(int64_t v) { return (RElem){0, 0, 0, v, 0}; }
static inline int re_es_const(RElem r) { return !r.is_xor && r.cx == 0 && r.cy == 0 && r.cyy == 0; }

static void rondas_libre(JitRondas *jr) {
    if (!jr) return;
    free(jr->pm16_sq);
    free(jr->pm16_red);
    free(jr->claves);
    free(jr->kc);
    free(jr->flags);
    free(jr);
}

static void ronda_seg_init(RondaSeg *seg, uint32_t modulo, int ini) {
    memset(seg, 0, sizeof *seg);
    seg->modulo = modulo;
    seg->barrett_m = (uint32_t)((UINT64_C(1) << 32) / (uint64_t)modulo + 1u);
    seg->solo_quad = 1;
    seg->solo_add = 1;
    seg->ini = ini;
    seg->fin = ini;
    if ((modulo & (modulo - 1u)) == 0u) {
        uint8_t pb = 0;
        uint32_t t = modulo;
        while (t > 1u) { t >>= 1; pb++; }
        if (pb >= 1 && pb <= 16) {
            seg->es_pow2 = 1;
            seg->pow2_b = pb;
        }
    }
}

static void ronda_seg_finalizar(RondaSeg *seg) {
    uint32_t P = seg->modulo;
    if (!seg->es_pow2 && seg->solo_add) {
        if (P >= 2049u && P <= 4095u) {
            // Barrett-16 perezoso: x, y permanecen en [0, 2*P) con un solo clamp
            // al final del segmento (exacto para todo P en [2049, 4095]).
            seg->bar16_M = (uint16_t)((UINT32_C(1) << 26) / P);
            seg->bar16_M2 = (uint16_t)((UINT32_C(1) << 15) / P);
            seg->bar16_ok = 2;
        } else if (P >= 1025u && P <= 2048u) {
            seg->bar16_M = (uint16_t)((UINT32_C(1) << 24) / P);
            seg->bar16_M2 = (uint16_t)((UINT32_C(1) << 15) / P);
            seg->bar16_ok = 1;
        }
    }
}

static int detectar_rondas_mod(const Bloque *raiz, int *out_pre_fin, int *out_post_ini,
                               JitRondas **out_rondas) {
    if (!raiz || raiz->n < 256) return 0;
    // Prefijo permitido: cvi/cvr/exch y ternas "2 ±1 roll" completas. Nunca un
    // número suelto: con Pluma una ronda puede empezar por "0 index" y ese 0 no
    // debe devorarse como si fuera parte del prefijo.
    int pre_fin = 0;
    int hay_cvi = 0;
    int pre_es_cvi_id = 0;
    {
        struct { int id; int cvi; } e[2] = {{0, 0}, {1, 0}};
        while (pre_fin < raiz->n && pre_fin < 16) {
            const Item *it = &raiz->items[pre_fin];
            if (it->tipo == IT_OP) {
                if (it->op == OP_CVI) {
                    e[1].cvi = 1;
                    hay_cvi = 1;
                } else if (it->op == OP_CVR) {
                    // no cambia el valor simbólico
                } else if (it->op == OP_EXCH) {
                    int ti = e[0].id, tc = e[0].cvi;
                    e[0].id = e[1].id; e[0].cvi = e[1].cvi;
                    e[1].id = ti; e[1].cvi = tc;
                } else {
                    break;
                }
                pre_fin++;
            } else if (it->tipo == IT_NUM && pre_fin + 2 < raiz->n &&
                       raiz->items[pre_fin + 1].tipo == IT_NUM &&
                       raiz->items[pre_fin + 2].tipo == IT_OP &&
                       raiz->items[pre_fin + 2].op == OP_ROLL) {
                double dn = it->num, dj = raiz->items[pre_fin + 1].num;
                int64_t n = (int64_t)dn, j = (int64_t)dj;
                if (!isfinite(dn) || !isfinite(dj) || (double)n != dn || (double)j != dj ||
                    n != 2 || (j != 1 && j != -1))
                    break;
                int ti = e[0].id, tc = e[0].cvi;
                e[0].id = e[1].id; e[0].cvi = e[1].cvi;
                e[1].id = ti; e[1].cvi = tc;
                pre_fin += 3;
            } else {
                break;
            }
        }
        if (!hay_cvi) {
            pre_fin = 0;
        } else if (e[0].id == 0 && e[1].id == 1 && e[0].cvi && e[1].cvi) {
            pre_es_cvi_id = 1;
        }
    }

    int cap_k = 1024;
    RondaKC *kc = a_malloc((size_t)cap_k * sizeof *kc);
    uint8_t *flags = a_malloc((size_t)cap_k * sizeof *flags);
    if (!kc || !flags) { free(kc); free(flags); return 0; }
    int n_rondas = 0;
    int n_segs = 0;
    RondaSeg segs[JIT_RONDAS_SEG_MAX];
    memset(segs, 0, sizeof segs);
    int pos = pre_fin;
    int last_round_end = pre_fin;

    while (pos < raiz->n) {
        RElem stk[32];
        int sp = 2;
        stk[0] = (RElem){1, 0, 0, 0, 0};  // x
        stk[1] = (RElem){0, 1, 0, 0, 0};  // y
        int fin_r = -1;
        uint32_t mod_r = 0;
        uint16_t key_r = 0, coef_r = 0;
        uint8_t flag_r = 0;
        int i = pos;
        for (; i < raiz->n && i - pos < 64; i++) {
            const Item *it = &raiz->items[i];
            if (it->tipo == IT_NUM) {
                if (sp >= 32) break;
                double d = it->num;
                if (!isfinite(d) || d < -1000000000.0 || d > 1000000000.0) break;
                int64_t iv = (int64_t)d;
                if ((double)iv != d) break;
                stk[sp++] = re_const(iv);
                continue;
            }
            if (it->tipo != IT_OP) break;
            switch (it->op) {
            case OP_DUP:
                if (sp < 1 || sp >= 32) goto ronda_fail;
                stk[sp] = stk[sp - 1];
                sp++;
                break;
            case OP_EXCH: {
                if (sp < 2) goto ronda_fail;
                RElem tmp = stk[sp - 1]; stk[sp - 1] = stk[sp - 2]; stk[sp - 2] = tmp;
                break;
            }
            case OP_POP:
                if (sp < 1) goto ronda_fail;
                sp--;
                break;
            case OP_COPY: {
                if (sp < 1 || !re_es_const(stk[sp - 1])) goto ronda_fail;
                int64_t m = stk[--sp].c;
                if (m < 0 || m > sp || sp + m > 32) goto ronda_fail;
                for (int q = 0; q < (int)m; q++) stk[sp + q] = stk[sp - (int)m + q];
                sp += (int)m;
                break;
            }
            case OP_INDEX: {
                if (sp < 1 || !re_es_const(stk[sp - 1])) goto ronda_fail;
                int64_t m = stk[--sp].c;
                if (m < 0 || m >= sp || sp >= 32) goto ronda_fail;
                stk[sp] = stk[sp - 1 - (int)m];
                sp++;
                break;
            }
            case OP_ROLL: {
                if (sp < 2 || !re_es_const(stk[sp - 1]) || !re_es_const(stk[sp - 2])) goto ronda_fail;
                int64_t j = stk[--sp].c;
                int64_t n = stk[--sp].c;
                if (n < 0 || n > sp) goto ronda_fail;
                if (n > 1) {
                    int64_t sh = j % n;
                    if (sh < 0) sh += n;
                    if (sh > 0) {
                        RElem tmp[32];
                        int b = sp - (int)n;
                        for (int q = 0; q < (int)n; q++)
                            tmp[(q + (int)sh) % (int)n] = stk[b + q];
                        for (int q = 0; q < (int)n; q++) stk[b + q] = tmp[q];
                    }
                }
                break;
            }
            case OP_NEG:
                if (sp < 1 || stk[sp - 1].is_xor) goto ronda_fail;
                stk[sp - 1].cx = -stk[sp - 1].cx;
                stk[sp - 1].cy = -stk[sp - 1].cy;
                stk[sp - 1].cyy = -stk[sp - 1].cyy;
                stk[sp - 1].c = -stk[sp - 1].c;
                break;
            case OP_ADD:
                if (sp < 2 || stk[sp - 1].is_xor || stk[sp - 2].is_xor) goto ronda_fail;
                stk[sp - 2].cx += stk[sp - 1].cx;
                stk[sp - 2].cy += stk[sp - 1].cy;
                stk[sp - 2].cyy += stk[sp - 1].cyy;
                stk[sp - 2].c += stk[sp - 1].c;
                sp--;
                break;
            case OP_SUB:
                if (sp < 2 || stk[sp - 1].is_xor || stk[sp - 2].is_xor) goto ronda_fail;
                stk[sp - 2].cx -= stk[sp - 1].cx;
                stk[sp - 2].cy -= stk[sp - 1].cy;
                stk[sp - 2].cyy -= stk[sp - 1].cyy;
                stk[sp - 2].c -= stk[sp - 1].c;
                sp--;
                break;
            case OP_MUL: {
                if (sp < 2 || stk[sp - 1].is_xor || stk[sp - 2].is_xor) goto ronda_fail;
                RElem a = stk[sp - 2], b = stk[sp - 1];
                if (re_es_const(a)) {
                    stk[sp - 2] = (RElem){b.cx * a.c, b.cy * a.c, b.cyy * a.c, b.c * a.c, 0};
                } else if (re_es_const(b)) {
                    stk[sp - 2] = (RElem){a.cx * b.c, a.cy * b.c, a.cyy * b.c, a.c * b.c, 0};
                } else if (a.cx == 0 && a.cy == 1 && a.cyy == 0 && a.c == 0 &&
                           b.cx == 0 && b.cy == 1 && b.cyy == 0 && b.c == 0) {
                    stk[sp - 2] = (RElem){0, 0, 1, 0, 0};  // y * y
                } else {
                    goto ronda_fail;
                }
                sp--;
                break;
            }
            case OP_XOR: {
                if (sp < 2 || stk[sp - 1].is_xor || stk[sp - 2].is_xor) goto ronda_fail;
                RElem a = stk[sp - 2], b = stk[sp - 1];
                if (a.cx == 1 && a.cy == 0 && a.cyy == 0 && a.c == 0 && b.cx == 0) {
                    stk[sp - 2] = (RElem){1, b.cy, b.cyy, b.c, 1};
                } else if (b.cx == 1 && b.cy == 0 && b.cyy == 0 && b.c == 0 && a.cx == 0) {
                    stk[sp - 2] = (RElem){1, a.cy, a.cyy, a.c, 1};
                } else {
                    goto ronda_fail;
                }
                sp--;
                break;
            }
            case OP_MOD:
            case OP_AND: {
                if (sp != 3) goto ronda_fail;
                RElem bot = stk[0];
                if (bot.is_xor || bot.cx != 0 || bot.cy != 1 || bot.cyy != 0 || bot.c != 0)
                    goto ronda_fail;
                RElem expr = stk[1], mval = stk[2];
                if (it->op == OP_AND && !re_es_const(mval) && re_es_const(expr)) {
                    RElem tmp = expr; expr = mval; mval = tmp;
                }
                if (!re_es_const(mval)) goto ronda_fail;
                int64_t p;
                if (it->op == OP_MOD) {
                    p = mval.c;
                    if (p < 2 || p > 65535) goto ronda_fail;
                } else {
                    int64_t mask = mval.c;
                    if (mask < 1 || mask > 65535 || ((mask + 1) & mask) != 0) goto ronda_fail;
                    p = mask + 1;
                }
                int es_pow2 = ((p & (p - 1)) == 0);
                if (expr.cx != 1) goto ronda_fail;
                if (expr.is_xor) flag_r |= RONDA_FLAG_XOR;
                if (expr.cyy == 1 && expr.cy == 0) {
                    coef_r = 0;
                } else if (expr.cyy == 0 && expr.cy >= 0) {
                    int64_t cc = expr.cy;
                    if (cc >= p) {
                        if (expr.is_xor && !es_pow2) goto ronda_fail;
                        cc %= p;
                    }
                    coef_r = (uint16_t)cc;
                    flag_r |= RONDA_FLAG_LIN;
                } else {
                    goto ronda_fail;
                }
                int64_t k = expr.c;
                if (k < 0 || k >= p) {
                    if (expr.is_xor && (!es_pow2 || k < 0)) goto ronda_fail;
                    k %= p;
                    if (k < 0) k += p;
                }
                mod_r = (uint32_t)p;
                key_r = (uint16_t)k;
                fin_r = i + 1;
                goto ronda_ok;
            }
            default:
                goto ronda_fail;
            }
        }
ronda_fail:
        break;
ronda_ok:
        if (n_segs == 0) {
            ronda_seg_init(&segs[0], mod_r, 0);
            n_segs = 1;
        } else if (mod_r != segs[n_segs - 1].modulo) {
            if (n_segs >= JIT_RONDAS_SEG_MAX) break;
            ronda_seg_init(&segs[n_segs], mod_r, n_rondas);
            n_segs++;
        }
        if (n_rondas == cap_k) {
            cap_k *= 2;
            RondaKC *nkc = a_realloc(kc, (size_t)cap_k * sizeof *nkc);
            uint8_t *nfl = a_realloc(flags, (size_t)cap_k * sizeof *nfl);
            if (!nkc || !nfl) { free(nkc ? nkc : kc); free(nfl ? nfl : flags); return 0; }
            kc = nkc;
            flags = nfl;
        }
        kc[n_rondas] = (RondaKC){key_r, coef_r};
        flags[n_rondas] = flag_r;
        n_rondas++;
        RondaSeg *cur = &segs[n_segs - 1];
        cur->fin = n_rondas;
        if (flag_r & RONDA_FLAG_LIN) cur->solo_quad = 0;
        if (flag_r & RONDA_FLAG_XOR) cur->solo_add = 0;
        pos = fin_r;
        last_round_end = fin_r;
    }

    if (n_rondas < 64 || n_segs == 0 || segs[0].modulo < 2) {
        free(kc);
        free(flags);
        return 0;
    }
    for (int s = 0; s < n_segs; s++) ronda_seg_finalizar(&segs[s]);

    JitRondas *jr = a_calloc(1, sizeof *jr);
    if (!jr) { free(kc); free(flags); return 0; }
    uint32_t modulo = segs[0].modulo;
    jr->modulo = modulo;
    jr->barrett_m = segs[0].barrett_m;
    float inv_f = (float)(1.0 / (double)modulo);
    while ((double)inv_f * (double)modulo < 1.0) inv_f = nextafterf(inv_f, INFINITY);
    jr->inv_p_f = inv_f;
    jr->kc = kc;
    jr->flags = flags;
    jr->n_rondas = n_rondas;
    jr->hay_pre_cvi = hay_cvi;
    jr->pre_es_cvi_id = (uint8_t)pre_es_cvi_id;
    jr->n_segs = n_segs;
    memcpy(jr->segs, segs, (size_t)n_segs * sizeof(RondaSeg));

    // Ruta rápida PM16 preservada para cadenas de un único segmento cuadrático+add.
    if (n_segs == 1 && segs[0].solo_quad && segs[0].solo_add) {
        uint16_t *claves = a_malloc((size_t)n_rondas * sizeof *claves);
        if (claves) {
            for (int r = 0; r < n_rondas; r++) claves[r] = kc[r].k;
            jr->claves = claves;
            // Detecta módulos pseudo-Mersenne P = 2^b - c (c pequeño) donde 2 pliegues
            // sustituyen por completo a float32/Barrett con aritmética entera exacta.
            uint32_t b = 0;
            while ((UINT32_C(1) << b) < modulo && b < 30) b++;
            if (b >= 8 && b <= 15) {
                uint64_t pow2 = UINT64_C(1) << b;
                uint64_t c = pow2 - (uint64_t)modulo;
                uint64_t mx = (uint64_t)(modulo - 1u) * (uint64_t)(modulo - 1u) + 2u * (uint64_t)(modulo - 1u);
                if (c >= 1 && c <= 16 && mx < (UINT64_C(1) << 31)) {
                    uint64_t mask = pow2 - 1u;
                    uint64_t f1 = mask + c * (mx >> b);
                    uint64_t f2 = mask + c * (f1 >> b);
                    if (f2 < 2u * (uint64_t)modulo) {
                        jr->pm_b = (uint8_t)b;
                        jr->pm_c = (uint8_t)c;
                        uint64_t B = (uint64_t)modulo - 1u;
                        for (int iter = 0; iter < 4; iter++) {
                            uint64_t mx_l = B * B + B + ((uint64_t)modulo - 1u);
                            if (mx_l >= (UINT64_C(1) << 31)) break;
                            uint64_t f1_max = mask + c * (mx_l >> b);
                            uint64_t q2 = f1_max >> b;
                            uint64_t hi_max = (f1_max & mask) + c * q2;
                            uint64_t hi_ant = q2 > 0 ? mask + c * (q2 - 1) : 0;
                            uint64_t B_next = hi_max > hi_ant ? hi_max : hi_ant;
                            if (B_next >= 2u * (uint64_t)modulo) break;
                            if (B_next <= B) { jr->pm_lazy = 1; break; }
                            B = B_next;
                        }
                        if (b <= 14) {
                            uint64_t M = UINT64_C(1) << (15u - b);
                            uint64_t MP = M * (uint64_t)modulo;
                            uint64_t Mc = M * c;
                            if (MP < 65536u) {
                                uint64_t B16 = (uint64_t)modulo - 1u;
                                for (int iter = 0; iter < 6; iter++) {
                                    if (B16 >= 32768u) break;
                                    uint64_t q1_max = (B16 * B16) >> 15;
                                    if (q1_max >= 32768u) break;
                                    uint64_t t_max = B16 + ((uint64_t)modulo - 1u) + 32767u + Mc * q1_max;
                                    if (t_max > 65535u) break;
                                    uint64_t q2_max = t_max >> b;
                                    uint64_t hi_max = (t_max & mask) + c * q2_max;
                                    uint64_t hi_ant = q2_max > 0 ? mask + c * (q2_max - 1u) : 0;
                                    uint64_t B_next = hi_max > hi_ant ? hi_max : hi_ant;
                                    if (B_next >= 2u * (uint64_t)modulo) break;
                                    if (B_next <= B16) {
                                        jr->pm16_ok = 1;
                                        jr->pm16_mp = (uint16_t)MP;
                                        break;
                                    }
                                    B16 = B_next;
                                }
                            }
                        }
                    }
                }
            }
#if defined(__ARM_NEON) && defined(__aarch64__)
            if (jr->pm16_ok && modulo <= 4096u) {
                uint16_t *sq = a_malloc((size_t)modulo * sizeof *sq);
                uint16_t *red = a_malloc((size_t)(3u * modulo) * sizeof *red);
                if (sq && red) {
                    for (uint32_t v = 0; v < modulo; v++)
                        sq[v] = (uint16_t)(((uint64_t)v * (uint64_t)v) % (uint64_t)modulo);
                    for (uint32_t t = 0; t < 3u * modulo; t++)
                        red[t] = (uint16_t)(t % modulo);
                    jr->pm16_sq = sq;
                    jr->pm16_red = red;
                } else {
                    free(sq);
                    free(red);
                }
            }
#endif
        }
    }
    *out_pre_fin = pre_fin;
    *out_post_ini = last_round_end;
    *out_rondas = jr;
    return 1;
}

static void rondas_eval_uno(const JitRondas *jr, double x0, double y0, double *ox, double *oy) {
    uint32_t P0 = jr->modulo;
    const RondaKC *kc = jr->kc;
    const uint8_t *fl = jr->flags;
    if (x0 >= 0.0 && y0 >= 0.0 && x0 < (double)P0 && y0 < (double)P0 &&
        floor(x0) == x0 && floor(y0) == y0) {
        uint32_t x = (uint32_t)x0, y = (uint32_t)y0;
        for (int s = 0; s < jr->n_segs; s++) {
            const RondaSeg *seg = &jr->segs[s];
            uint32_t P = seg->modulo;
            if (s > 0 && P < jr->segs[s - 1].modulo) { x %= P; y %= P; }
            if (seg->es_pow2) {
                uint32_t mask = P - 1u;
                for (int r = seg->ini; r < seg->fin; r++) {
                    uint8_t f = fl[r];
                    uint32_t m = (f & RONDA_FLAG_LIN) ? (uint32_t)kc[r].c : y;
                    uint32_t val = y * m + (uint32_t)kc[r].k;
                    uint32_t nxt = ((f & RONDA_FLAG_XOR) ? (x ^ val) : (x + val)) & mask;
                    x = y;
                    y = nxt;
                }
            } else {
                uint32_t M = seg->barrett_m;
                for (int r = seg->ini; r < seg->fin; r++) {
                    uint8_t f = fl[r];
                    uint32_t m = (f & RONDA_FLAG_LIN) ? (uint32_t)kc[r].c : y;
                    uint32_t val = y * m + (uint32_t)kc[r].k;
                    uint32_t t = (f & RONDA_FLAG_XOR) ? (x ^ val) : (x + val);
                    uint32_t q = (uint32_t)(((uint64_t)t * (uint64_t)M) >> 32);
                    int32_t rem = (int32_t)(t - q * P);
                    if (rem < 0) rem += (int32_t)P;
                    x = y;
                    y = (uint32_t)rem;
                }
            }
        }
        *ox = (double)x;
        *oy = (double)y;
        return;
    }
    double x = x0, y = y0;
    for (int s = 0; s < jr->n_segs; s++) {
        const RondaSeg *seg = &jr->segs[s];
        double pd = (double)seg->modulo;
        for (int r = seg->ini; r < seg->fin; r++) {
            uint8_t f = fl[r];
            double m = (f & RONDA_FLAG_LIN) ? (double)kc[r].c : y;
            double val = y * m + (double)kc[r].k;
            double t;
            if (f & RONDA_FLAG_XOR) {
                if (!isfinite(x) || !isfinite(val) || floor(x) != x || floor(val) != val) {
                    *ox = NAN; *oy = NAN; return;
                }
                t = (double)((int64_t)x ^ (int64_t)val);
            } else {
                t = x + val;
            }
            double rem = ay_mod(t, pd);
            if (!isfinite(rem)) { *ox = rem; *oy = rem; return; }
            x = y;
            y = rem;
        }
    }
    *ox = x;
    *oy = y;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
// Un pliegue pseudo-Mersenne y un recorte canónico sobre un valor < 2^31.
// Con P = 2^12 - 3 el pliegue se hace con desplazamientos (2 ciclos) en vez del
// vpmulld general (~10 ciclos); en ambos casos hacen falta DOS pliegues.
#define PM_UN_PLIEGUE(t)                                                       \
    do {                                                                       \
        __m256i h_ = corto ? _mm256_srli_epi32((t), 12)                         \
                           : _mm256_srlv_epi32((t), vshift);                    \
        __m256i hi_ = corto ? _mm256_add_epi32(h_, _mm256_slli_epi32(h_, 1))    \
                            : _mm256_mullo_epi32(h_, vc);                       \
        (t) = _mm256_add_epi32(_mm256_and_si256((t), vmask), hi_);              \
    } while (0)
#define PM_PLIEGUE(t)                                                          \
    do {                                                                       \
        PM_UN_PLIEGUE(t);                                                      \
        PM_UN_PLIEGUE(t);                                                      \
    } while (0)
#define PM_RECORTA(t)                                                          \
    ((t) = _mm256_sub_epi32((t),                                                \
                           _mm256_and_si256(_mm256_cmpgt_epi32((t), vPm1), vP)))

// Dos vectores a la vez (16 px por iteración): con pm_lazy no hay clamp por
// ronda y el desenrollado 2× evita las copias de intercambio x = y; y = t.
__attribute__((target("avx2")))
static void rondas_eval_bloque32_pm_avx2(const JitRondas *jr, uint32_t x[32], uint32_t y[32]) {
    const uint32_t P = jr->modulo;
    const int R = jr->n_rondas;
    const uint16_t *ks = jr->claves;
    const int lazy = jr->pm_lazy != 0;
    const int corto = jr->pm_b == 12 && jr->pm_c == 3;
    const __m256i vmask = _mm256_set1_epi32((int)((UINT32_C(1) << jr->pm_b) - 1u));
    const __m256i vshift = _mm256_set1_epi32((int)jr->pm_b);
    const __m256i vc = _mm256_set1_epi32((int)jr->pm_c);
    const __m256i vP = _mm256_set1_epi32((int)P);
    const __m256i vPm1 = _mm256_set1_epi32((int)(P - 1u));
    for (int blk = 0; blk < 32; blk += 16) {
        __m256i x0 = _mm256_loadu_si256((const __m256i *)(x + blk));
        __m256i y0 = _mm256_loadu_si256((const __m256i *)(y + blk));
        __m256i x1 = _mm256_loadu_si256((const __m256i *)(x + blk + 8));
        __m256i y1 = _mm256_loadu_si256((const __m256i *)(y + blk + 8));
        int r = 0;
        if (lazy) {
            for (; r + 1 < R; r += 2) {
                __m256i vk = _mm256_set1_epi32((int)ks[r]);
                __m256i t0 = _mm256_add_epi32(_mm256_add_epi32(x0, vk), _mm256_mullo_epi32(y0, y0));
                __m256i t1 = _mm256_add_epi32(_mm256_add_epi32(x1, vk), _mm256_mullo_epi32(y1, y1));
                PM_PLIEGUE(t0);
                PM_PLIEGUE(t1);
                vk = _mm256_set1_epi32((int)ks[r + 1]);
                __m256i u0 = _mm256_add_epi32(_mm256_add_epi32(y0, vk), _mm256_mullo_epi32(t0, t0));
                __m256i u1 = _mm256_add_epi32(_mm256_add_epi32(y1, vk), _mm256_mullo_epi32(t1, t1));
                PM_PLIEGUE(u0);
                PM_PLIEGUE(u1);
                x0 = t0; y0 = u0;
                x1 = t1; y1 = u1;
            }
            if (r < R) {
                __m256i vk = _mm256_set1_epi32((int)ks[r]);
                __m256i t0 = _mm256_add_epi32(_mm256_add_epi32(x0, vk), _mm256_mullo_epi32(y0, y0));
                __m256i t1 = _mm256_add_epi32(_mm256_add_epi32(x1, vk), _mm256_mullo_epi32(y1, y1));
                PM_PLIEGUE(t0);
                PM_PLIEGUE(t1);
                x0 = y0; y0 = t0;
                x1 = y1; y1 = t1;
            }
            PM_RECORTA(x0);
            PM_RECORTA(y0);
            PM_RECORTA(x1);
            PM_RECORTA(y1);
        } else {
            for (; r < R; r++) {
                __m256i vk = _mm256_set1_epi32((int)ks[r]);
                __m256i t0 = _mm256_add_epi32(_mm256_add_epi32(x0, vk), _mm256_mullo_epi32(y0, y0));
                __m256i t1 = _mm256_add_epi32(_mm256_add_epi32(x1, vk), _mm256_mullo_epi32(y1, y1));
                PM_PLIEGUE(t0);
                PM_PLIEGUE(t1);
                PM_RECORTA(t0);
                PM_RECORTA(t1);
                x0 = y0; y0 = t0;
                x1 = y1; y1 = t1;
            }
        }
        _mm256_storeu_si256((__m256i *)(x + blk), x0);
        _mm256_storeu_si256((__m256i *)(y + blk), y0);
        _mm256_storeu_si256((__m256i *)(x + blk + 8), x1);
        _mm256_storeu_si256((__m256i *)(y + blk + 8), y1);
    }
}
#undef PM_UN_PLIEGUE
#undef PM_PLIEGUE
#undef PM_RECORTA

__attribute__((target("avx2")))
static void rondas_eval_bloque32_avx2(const JitRondas *jr, uint32_t x[32], uint32_t y[32]) {
    uint32_t P = jr->modulo;
    int R = jr->n_rondas;
    const uint16_t *ks = jr->claves;
    __m256i x0 = _mm256_loadu_si256((const __m256i *)(x + 0));
    __m256i y0 = _mm256_loadu_si256((const __m256i *)(y + 0));
    __m256i x1 = _mm256_loadu_si256((const __m256i *)(x + 8));
    __m256i y1 = _mm256_loadu_si256((const __m256i *)(y + 8));
    __m256i x2 = _mm256_loadu_si256((const __m256i *)(x + 16));
    __m256i y2 = _mm256_loadu_si256((const __m256i *)(y + 16));
    __m256i x3 = _mm256_loadu_si256((const __m256i *)(x + 24));
    __m256i y3 = _mm256_loadu_si256((const __m256i *)(y + 24));
    const __m256 vinv = _mm256_set1_ps(jr->inv_p_f);
    const __m256i vP = _mm256_set1_epi32((int)P);
    for (int r = 0; r < R; r++) {
        __m256i vk = _mm256_set1_epi32((int)ks[r]);
        __m256i t0 = _mm256_add_epi32(_mm256_add_epi32(x0, vk), _mm256_mullo_epi32(y0, y0));
        __m256i t1 = _mm256_add_epi32(_mm256_add_epi32(x1, vk), _mm256_mullo_epi32(y1, y1));
        __m256i t2 = _mm256_add_epi32(_mm256_add_epi32(x2, vk), _mm256_mullo_epi32(y2, y2));
        __m256i t3 = _mm256_add_epi32(_mm256_add_epi32(x3, vk), _mm256_mullo_epi32(y3, y3));
        __m256i q0 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_cvtepi32_ps(t0), vinv));
        __m256i q1 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_cvtepi32_ps(t1), vinv));
        __m256i q2 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_cvtepi32_ps(t2), vinv));
        __m256i q3 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_cvtepi32_ps(t3), vinv));
        __m256i r0 = _mm256_sub_epi32(t0, _mm256_mullo_epi32(q0, vP));
        __m256i r1 = _mm256_sub_epi32(t1, _mm256_mullo_epi32(q1, vP));
        __m256i r2 = _mm256_sub_epi32(t2, _mm256_mullo_epi32(q2, vP));
        __m256i r3 = _mm256_sub_epi32(t3, _mm256_mullo_epi32(q3, vP));
        r0 = _mm256_add_epi32(r0, _mm256_and_si256(_mm256_srai_epi32(r0, 31), vP));
        r1 = _mm256_add_epi32(r1, _mm256_and_si256(_mm256_srai_epi32(r1, 31), vP));
        r2 = _mm256_add_epi32(r2, _mm256_and_si256(_mm256_srai_epi32(r2, 31), vP));
        r3 = _mm256_add_epi32(r3, _mm256_and_si256(_mm256_srai_epi32(r3, 31), vP));
        x0 = y0; y0 = r0;
        x1 = y1; y1 = r1;
        x2 = y2; y2 = r2;
        x3 = y3; y3 = r3;
    }
    _mm256_storeu_si256((__m256i *)(x + 0), x0);
    _mm256_storeu_si256((__m256i *)(y + 0), y0);
    _mm256_storeu_si256((__m256i *)(x + 8), x1);
    _mm256_storeu_si256((__m256i *)(y + 8), y1);
    _mm256_storeu_si256((__m256i *)(x + 16), x2);
    _mm256_storeu_si256((__m256i *)(y + 16), y2);
    _mm256_storeu_si256((__m256i *)(x + 24), x3);
    _mm256_storeu_si256((__m256i *)(y + 24), y3);
}

// Núcleo AVX2 del bucle cuadrático-trigonométrico para 4 píxeles a la vez.
// Avanza en lockstep solo mientras en los cuatro carriles el paso escalar sea
// trivial: dentro del conjunto (mag < r2, que vale para las dos formas de la
// condición), sin trampa posible (el filtro de cuadrante ya descarta el
// producto de senos), con qx/qy en rango y sin punto fijo. Cada paso hace
// exactamente las mismas operaciones IEEE-754 que el bucle escalar, en el mismo
// orden y sin FMA, así que el estado que deja es bit a bit el mismo.
// Devuelve las iteraciones hechas; el resto lo termina ejecutar_simb_plan.
__attribute__((target("avx2")))
static int quad_eval_4_avx2(const SimbQuadTrig *q, double max_frac, int reps,
                           double cx[4], double cy[4], double zx[4], double zy[4],
                           double nn[4]) {
    const __m256d vcx = _mm256_loadu_pd(cx);
    const __m256d vcy = _mm256_loadu_pd(cy);
    __m256d vzx = _mm256_loadu_pd(zx);
    __m256d vzy = _mm256_loadu_pd(zy);
    __m256d vn = _mm256_loadu_pd(nn);
    const __m256d vkx90 = _mm256_set1_pd(q->k_x * (1.0 / 90.0));
    const __m256d vky90 = _mm256_set1_pd(q->k_y * (1.0 / 90.0));
    const __m256d vr2 = _mm256_set1_pd(q->r2);
    const __m256d vdn = _mm256_set1_pd(q->delta_n);
    const __m256d vkxy = _mm256_set1_pd(q->k_xy);
    const __m256d vmax = _mm256_set1_pd(max_frac);
    const __m256d vlim = _mm256_set1_pd(1e9);
    const __m256d vmenoslim = _mm256_set1_pd(-1e9);
    // Máscara de valor absoluto de un double: ~(-0.0) = 0x7FFF...
    const __m256d vmenoscero = _mm256_set1_pd(-0.0);
    const __m256d vmedio = _mm256_set1_pd(0.5);
    const __m256d vmenosmedio = _mm256_set1_pd(-0.5);
    const __m128i vuno = _mm_set1_epi32(1);
    const __m128i vtres = _mm_set1_epi32(3);
    const __m128i vcero = _mm_setzero_si128();
    // Detección de ciclos de Brent: los bulbos de periodo 2, 3, 4... cierran la
    // órbita en pocas vueltas en vez de agotar las repeticiones.
    __m256i vsnap_x = _mm256_castpd_si256(vzx);
    __m256i vsnap_y = _mm256_castpd_si256(vzy);
    int snap_len = 1, snap_step = 0;
    int iter = 0;
    while (iter < reps) {
        const __m256d vzx2 = _mm256_mul_pd(vzx, vzx);
        const __m256d vzy2 = _mm256_mul_pd(vzy, vzy);
        const __m256d vmag = _mm256_add_pd(vzx2, vzy2);
        if (_mm256_movemask_pd(_mm256_cmp_pd(vmag, vr2, _CMP_LT_OQ)) != 0xF) break;
        __m256d vdx = _mm256_sub_pd(vzx2, vzy2);
        if (q->abs_tx) vdx = _mm256_andnot_pd(vmenoscero, vdx);
        const __m256d vtx = _mm256_add_pd(vdx, vcx);
        const __m256d vzye = q->abs_zy ? _mm256_andnot_pd(vmenoscero, vzy) : vzy;
        __m256d vp = _mm256_mul_pd(_mm256_mul_pd(vzx, vzye), vkxy);
        if (q->abs_ty) vp = _mm256_andnot_pd(vmenoscero, vp);
        const __m256d vty = _mm256_add_pd(vp, vcy);
        const __m256d vqx = _mm256_mul_pd(vtx, vkx90);
        const __m256d vqy = _mm256_mul_pd(vty, vky90);
        // Fuera de (-1e9, 1e9) el filtro no decide y el escalar evalúa el seno.
        const __m256d vrango_x = _mm256_and_pd(_mm256_cmp_pd(vqx, vmenoslim, _CMP_GT_OQ),
                                              _mm256_cmp_pd(vqx, vlim, _CMP_LT_OQ));
        const __m256d vrango_y = _mm256_and_pd(_mm256_cmp_pd(vqy, vmenoslim, _CMP_GT_OQ),
                                              _mm256_cmp_pd(vqy, vlim, _CMP_LT_OQ));
        if (_mm256_movemask_pd(vrango_x) != 0xF || _mm256_movemask_pd(vrango_y) != 0xF)
            break;
        // Mismo redondeo que el escalar: trunc(qx + signo(qx)*0.5).
        const __m256d vrx = _mm256_add_pd(vqx, _mm256_blendv_pd(vmedio, vmenosmedio, vqx));
        const __m256d vry = _mm256_add_pd(vqy, _mm256_blendv_pd(vmedio, vmenosmedio, vqy));
        const __m128i kix = _mm256_cvttpd_epi32(vrx);
        const __m128i kiy = _mm256_cvttpd_epi32(vry);
        const __m256d vfx = _mm256_sub_pd(vqx, _mm256_cvtepi32_pd(kix));
        const __m256d vfy = _mm256_sub_pd(vqy, _mm256_cvtepi32_pd(kiy));
        const __m256d vfxok =
            _mm256_cmp_pd(_mm256_andnot_pd(vmenoscero, vfx), vmax, _CMP_LE_OQ);
        const __m256d vfyok =
            _mm256_cmp_pd(_mm256_andnot_pd(vmenoscero, vfy), vmax, _CMP_LE_OQ);
        // Peligro de trampa: cuadrante múltiplo de 4 y los dos |frac| cerca del
        // máximo. Si algún carril lo cumple, se sale al camino escalar exacto.
        const __m256d vparx = _mm256_castsi256_pd(_mm256_cvtepi32_epi64(
            _mm_cmpeq_epi32(_mm_and_si128(kix, vuno), vuno)));
        const __m256d vcuad = _mm256_castsi256_pd(_mm256_cvtepi32_epi64(
            _mm_cmpeq_epi32(_mm_and_si128(_mm_xor_si128(kix, kiy), vtres), vcero)));
        const __m256d vpeligro = _mm256_and_pd(_mm256_and_pd(vparx, vfxok),
                                              _mm256_and_pd(vcuad, vfyok));
        if (_mm256_movemask_pd(vpeligro) != 0) break;
        // Punto fijo: el escalar lo detecta por bits y sale del bucle.
        const __m256i vfijo = _mm256_and_si256(
            _mm256_cmpeq_epi64(_mm256_castpd_si256(vtx), _mm256_castpd_si256(vzx)),
            _mm256_cmpeq_epi64(_mm256_castpd_si256(vty), _mm256_castpd_si256(vzy)));
        if (_mm256_movemask_pd(_mm256_castsi256_pd(vfijo)) != 0) break;
        vzx = vtx;
        vzy = vty;
        vn = _mm256_add_pd(vn, vdn);
        iter++;
        // Si algún carril cierra ciclo, se sale aquí: el estado ya está
        // actualizado con la vuelta que cerró y el escalar remata bit a bit.
        const __m256i vciclo = _mm256_and_si256(
            _mm256_cmpeq_epi64(_mm256_castpd_si256(vtx), vsnap_x),
            _mm256_cmpeq_epi64(_mm256_castpd_si256(vty), vsnap_y));
        if (_mm256_movemask_pd(_mm256_castsi256_pd(vciclo)) != 0) break;
        if (++snap_step >= snap_len) {
            vsnap_x = _mm256_castpd_si256(vtx);
            vsnap_y = _mm256_castpd_si256(vty);
            snap_step = 0;
            if (snap_len < 1024) snap_len <<= 1;
        }
    }
    _mm256_storeu_pd(zx, vzx);
    _mm256_storeu_pd(zy, vzy);
    _mm256_storeu_pd(nn, vn);
    return iter;
}

// Núcleo AVX2 del bucle cuadrático puro para 4 píxeles a la vez. Avanza en
// lockstep solo mientras los cuatro carriles estén dentro (mag < r2), sin punto
// fijo y sin cerrar ciclo; el resto lo termina ejecutar_simb_plan, exacto.
__attribute__((target("avx2")))
static int quad_puro_eval_4_avx2(const SimbQuadPuro *q, int reps,
                                 double cx[4], double cy[4], double zx[4], double zy[4],
                                 double nn[4]) {
    const __m256d vcx = _mm256_loadu_pd(cx);
    const __m256d vcy = _mm256_loadu_pd(cy);
    __m256d vzx = _mm256_loadu_pd(zx);
    __m256d vzy = _mm256_loadu_pd(zy);
    __m256d vn = _mm256_loadu_pd(nn);
    const __m256d vr2 = _mm256_set1_pd(q->r2);
    const __m256d vdn = _mm256_set1_pd(q->delta_n);
    const __m256d vkxy = _mm256_set1_pd(q->k_xy);
    const __m256d vmenoscero = _mm256_set1_pd(-0.0);
    __m256i vsnap_x = _mm256_castpd_si256(vzx);
    __m256i vsnap_y = _mm256_castpd_si256(vzy);
    int snap_len = 1, snap_step = 0;
    int iter = 0;
    while (iter < reps) {
        const __m256d vzx2 = _mm256_mul_pd(vzx, vzx);
        const __m256d vzy2 = _mm256_mul_pd(vzy, vzy);
        const __m256d vmag = _mm256_add_pd(vzx2, vzy2);
        const __m256d vdentro = q->cond_es_le ? _mm256_cmp_pd(vmag, vr2, _CMP_LE_OQ)
                                              : _mm256_cmp_pd(vmag, vr2, _CMP_LT_OQ);
        if (_mm256_movemask_pd(vdentro) != 0xF) break;
        __m256d vdx = _mm256_sub_pd(vzx2, vzy2);
        if (q->abs_tx) vdx = _mm256_andnot_pd(vmenoscero, vdx);
        const __m256d vtx = _mm256_add_pd(vdx, vcx);
        const __m256d vzye = q->abs_zy ? _mm256_andnot_pd(vmenoscero, vzy) : vzy;
        __m256d vp = _mm256_mul_pd(_mm256_mul_pd(vzx, vzye), vkxy);
        if (q->abs_ty) vp = _mm256_andnot_pd(vmenoscero, vp);
        const __m256d vty = _mm256_add_pd(vp, vcy);
        // Punto fijo: se sale antes de actualizar y el escalar lo remata.
        const __m256i vfijo = _mm256_and_si256(
            _mm256_cmpeq_epi64(_mm256_castpd_si256(vtx), _mm256_castpd_si256(vzx)),
            _mm256_cmpeq_epi64(_mm256_castpd_si256(vty), _mm256_castpd_si256(vzy)));
        if (_mm256_movemask_pd(_mm256_castsi256_pd(vfijo)) != 0) break;
        vzx = vtx;
        vzy = vty;
        vn = _mm256_add_pd(vn, vdn);
        iter++;
        const __m256i vciclo = _mm256_and_si256(
            _mm256_cmpeq_epi64(_mm256_castpd_si256(vtx), vsnap_x),
            _mm256_cmpeq_epi64(_mm256_castpd_si256(vty), vsnap_y));
        if (_mm256_movemask_pd(_mm256_castsi256_pd(vciclo)) != 0) break;
        if (++snap_step >= snap_len) {
            vsnap_x = _mm256_castpd_si256(vtx);
            vsnap_y = _mm256_castpd_si256(vty);
            snap_step = 0;
            if (snap_len < 1024) snap_len <<= 1;
        }
    }
    _mm256_storeu_pd(zx, vzx);
    _mm256_storeu_pd(zy, vzy);
    _mm256_storeu_pd(nn, vn);
    return iter;
}
#endif

#if defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
// Comprobación de máscaras de 64 bits por carril sin depender del tipo exacto
// que devuelva cada intrínseco: todos son todo-unos o cero por carril.
static inline int ambos_u64(uint64x2_t m) {
    return (vgetq_lane_u64(m, 0) & vgetq_lane_u64(m, 1)) != 0;
}

static inline int alguno_u64(uint64x2_t m) {
    return (vgetq_lane_u64(m, 0) | vgetq_lane_u64(m, 1)) != 0;
}

// Núcleo NEON del bucle cuadrático-trigonométrico para 2 píxeles a la vez.
// Mismas guardas y mismas operaciones IEEE-754 que el escalar, sin FMA
// (vmulq/vaddq/vsubq), y Brent para los bulbos periódicos.
static int quad_eval_2_neon(const SimbQuadTrig *q, double max_frac, int reps,
                            double cx[2], double cy[2], double zx[2], double zy[2],
                            double nn[2]) {
    const float64x2_t vcx = vld1q_f64(cx);
    const float64x2_t vcy = vld1q_f64(cy);
    float64x2_t vzx = vld1q_f64(zx);
    float64x2_t vzy = vld1q_f64(zy);
    float64x2_t vn = vld1q_f64(nn);
    const float64x2_t vkx90 = vdupq_n_f64(q->k_x * (1.0 / 90.0));
    const float64x2_t vky90 = vdupq_n_f64(q->k_y * (1.0 / 90.0));
    const float64x2_t vr2 = vdupq_n_f64(q->r2);
    const float64x2_t vdn = vdupq_n_f64(q->delta_n);
    const float64x2_t vkxy = vdupq_n_f64(q->k_xy);
    const float64x2_t vmax = vdupq_n_f64(max_frac);
    const float64x2_t vlim = vdupq_n_f64(1e9);
    const float64x2_t vmenoslim = vdupq_n_f64(-1e9);
    const float64x2_t vmedio = vdupq_n_f64(0.5);
    const float64x2_t vmenosmedio = vdupq_n_f64(-0.5);
    const int64x2_t vuno = vdupq_n_s64(1);
    const int64x2_t vtres = vdupq_n_s64(3);
    const int64x2_t vcero = vdupq_n_s64(0);
    uint64x2_t vsnap_x = vreinterpretq_u64_f64(vzx);
    uint64x2_t vsnap_y = vreinterpretq_u64_f64(vzy);
    int snap_len = 1, snap_step = 0;
    int iter = 0;
    while (iter < reps) {
        const float64x2_t vzx2 = vmulq_f64(vzx, vzx);
        const float64x2_t vzy2 = vmulq_f64(vzy, vzy);
        const float64x2_t vmag = vaddq_f64(vzx2, vzy2);
        if (!ambos_u64(vcltq_f64(vmag, vr2))) break;
        float64x2_t vdx = vsubq_f64(vzx2, vzy2);
        if (q->abs_tx) vdx = vabsq_f64(vdx);
        const float64x2_t vtx = vaddq_f64(vdx, vcx);
        const float64x2_t vzye = q->abs_zy ? vabsq_f64(vzy) : vzy;
        float64x2_t vp = vmulq_f64(vmulq_f64(vzx, vzye), vkxy);
        if (q->abs_ty) vp = vabsq_f64(vp);
        const float64x2_t vty = vaddq_f64(vp, vcy);
        const float64x2_t vqx = vmulq_f64(vtx, vkx90);
        const float64x2_t vqy = vmulq_f64(vty, vky90);
        const uint64x2_t vrango_x = vandq_u64(vcgtq_f64(vqx, vmenoslim), vcltq_f64(vqx, vlim));
        const uint64x2_t vrango_y = vandq_u64(vcgtq_f64(vqy, vmenoslim), vcltq_f64(vqy, vlim));
        if (!ambos_u64(vrango_x) || !ambos_u64(vrango_y)) break;
        // Mismo redondeo que el escalar: trunc(q + signo(q)*0.5).
        const float64x2_t vrx =
            vaddq_f64(vqx, vbslq_f64(vcltzq_f64(vqx), vmenosmedio, vmedio));
        const float64x2_t vry =
            vaddq_f64(vqy, vbslq_f64(vcltzq_f64(vqy), vmenosmedio, vmedio));
        const int64x2_t kix = vcvtq_s64_f64(vrx);
        const int64x2_t kiy = vcvtq_s64_f64(vry);
        const float64x2_t vfx = vsubq_f64(vqx, vcvtq_f64_s64(kix));
        const float64x2_t vfy = vsubq_f64(vqy, vcvtq_f64_s64(kiy));
        const uint64x2_t vfxok = vcleq_f64(vabsq_f64(vfx), vmax);
        const uint64x2_t vfyok = vcleq_f64(vabsq_f64(vfy), vmax);
        const uint64x2_t vparx = vceqq_s64(vandq_s64(kix, vuno), vuno);
        const uint64x2_t vcuad = vceqq_s64(vandq_s64(veorq_s64(kix, kiy), vtres), vcero);
        const uint64x2_t vpeligro = vandq_u64(vandq_u64(vparx, vfxok),
                                             vandq_u64(vcuad, vfyok));
        if (alguno_u64(vpeligro)) break;
        const uint64x2_t vfijo = vandq_u64(vceqq_u64(vreinterpretq_u64_f64(vtx),
                                                     vreinterpretq_u64_f64(vzx)),
                                           vceqq_u64(vreinterpretq_u64_f64(vty),
                                                     vreinterpretq_u64_f64(vzy)));
        if (alguno_u64(vfijo)) break;
        vzx = vtx;
        vzy = vty;
        vn = vaddq_f64(vn, vdn);
        iter++;
        const uint64x2_t vciclo = vandq_u64(vceqq_u64(vreinterpretq_u64_f64(vtx), vsnap_x),
                                            vceqq_u64(vreinterpretq_u64_f64(vty), vsnap_y));
        if (alguno_u64(vciclo)) break;
        if (++snap_step >= snap_len) {
            vsnap_x = vreinterpretq_u64_f64(vtx);
            vsnap_y = vreinterpretq_u64_f64(vty);
            snap_step = 0;
            if (snap_len < 1024) snap_len <<= 1;
        }
    }
    vst1q_f64(zx, vzx);
    vst1q_f64(zy, vzy);
    vst1q_f64(nn, vn);
    return iter;
}

// Núcleo NEON del bucle cuadrático puro para 2 píxeles a la vez.
static int quad_puro_eval_2_neon(const SimbQuadPuro *q, int reps,
                                 double cx[2], double cy[2], double zx[2], double zy[2],
                                 double nn[2]) {
    const float64x2_t vcx = vld1q_f64(cx);
    const float64x2_t vcy = vld1q_f64(cy);
    float64x2_t vzx = vld1q_f64(zx);
    float64x2_t vzy = vld1q_f64(zy);
    float64x2_t vn = vld1q_f64(nn);
    const float64x2_t vr2 = vdupq_n_f64(q->r2);
    const float64x2_t vdn = vdupq_n_f64(q->delta_n);
    const float64x2_t vkxy = vdupq_n_f64(q->k_xy);
    uint64x2_t vsnap_x = vreinterpretq_u64_f64(vzx);
    uint64x2_t vsnap_y = vreinterpretq_u64_f64(vzy);
    int snap_len = 1, snap_step = 0;
    int iter = 0;
    while (iter < reps) {
        const float64x2_t vzx2 = vmulq_f64(vzx, vzx);
        const float64x2_t vzy2 = vmulq_f64(vzy, vzy);
        const float64x2_t vmag = vaddq_f64(vzx2, vzy2);
        const uint64x2_t vdentro = q->cond_es_le ? vcleq_f64(vmag, vr2) : vcltq_f64(vmag, vr2);
        if (!ambos_u64(vdentro)) break;
        float64x2_t vdx = vsubq_f64(vzx2, vzy2);
        if (q->abs_tx) vdx = vabsq_f64(vdx);
        const float64x2_t vtx = vaddq_f64(vdx, vcx);
        const float64x2_t vzye = q->abs_zy ? vabsq_f64(vzy) : vzy;
        float64x2_t vp = vmulq_f64(vmulq_f64(vzx, vzye), vkxy);
        if (q->abs_ty) vp = vabsq_f64(vp);
        const float64x2_t vty = vaddq_f64(vp, vcy);
        const uint64x2_t vfijo = vandq_u64(vceqq_u64(vreinterpretq_u64_f64(vtx),
                                                     vreinterpretq_u64_f64(vzx)),
                                           vceqq_u64(vreinterpretq_u64_f64(vty),
                                                     vreinterpretq_u64_f64(vzy)));
        if (alguno_u64(vfijo)) break;
        vzx = vtx;
        vzy = vty;
        vn = vaddq_f64(vn, vdn);
        iter++;
        const uint64x2_t vciclo = vandq_u64(vceqq_u64(vreinterpretq_u64_f64(vtx), vsnap_x),
                                            vceqq_u64(vreinterpretq_u64_f64(vty), vsnap_y));
        if (alguno_u64(vciclo)) break;
        if (++snap_step >= snap_len) {
            vsnap_x = vreinterpretq_u64_f64(vtx);
            vsnap_y = vreinterpretq_u64_f64(vty);
            snap_step = 0;
            if (snap_len < 1024) snap_len <<= 1;
        }
    }
    vst1q_f64(zx, vzx);
    vst1q_f64(zy, vzy);
    vst1q_f64(nn, vn);
    return iter;
}

// Núcleo NEON de 4 píxeles (2 × float64x2_t) del bucle cuadrático-trigonométrico
// para ocultar la latencia de FP en ARM64. Sin FMA (solo vmulq/vaddq/vsubq).
static int quad_eval_4_neon(const SimbQuadTrig *q, double max_frac, int reps,
                            double cx[4], double cy[4], double zx[4], double zy[4],
                            double nn[4]) {
    const float64x2_t vcx0 = vld1q_f64(cx);
    const float64x2_t vcx1 = vld1q_f64(cx + 2);
    const float64x2_t vcy0 = vld1q_f64(cy);
    const float64x2_t vcy1 = vld1q_f64(cy + 2);
    float64x2_t vzx0 = vld1q_f64(zx);
    float64x2_t vzx1 = vld1q_f64(zx + 2);
    float64x2_t vzy0 = vld1q_f64(zy);
    float64x2_t vzy1 = vld1q_f64(zy + 2);
    float64x2_t vn0 = vld1q_f64(nn);
    float64x2_t vn1 = vld1q_f64(nn + 2);
    const float64x2_t vkx90 = vdupq_n_f64(q->k_x * (1.0 / 90.0));
    const float64x2_t vky90 = vdupq_n_f64(q->k_y * (1.0 / 90.0));
    const float64x2_t vr2 = vdupq_n_f64(q->r2);
    const float64x2_t vdn = vdupq_n_f64(q->delta_n);
    const float64x2_t vkxy = vdupq_n_f64(q->k_xy);
    const float64x2_t vmax = vdupq_n_f64(max_frac);
    const float64x2_t vlim = vdupq_n_f64(1e9);
    const float64x2_t vmenoslim = vdupq_n_f64(-1e9);
    const float64x2_t vmedio = vdupq_n_f64(0.5);
    const float64x2_t vmenosmedio = vdupq_n_f64(-0.5);
    const int64x2_t vuno = vdupq_n_s64(1);
    const int64x2_t vtres = vdupq_n_s64(3);
    const int64x2_t vcero = vdupq_n_s64(0);
    uint64x2_t vsnap_x0 = vreinterpretq_u64_f64(vzx0);
    uint64x2_t vsnap_x1 = vreinterpretq_u64_f64(vzx1);
    uint64x2_t vsnap_y0 = vreinterpretq_u64_f64(vzy0);
    uint64x2_t vsnap_y1 = vreinterpretq_u64_f64(vzy1);
    int snap_len = 1, snap_step = 0;
    int iter = 0;
    while (iter < reps) {
        const float64x2_t vzx2_0 = vmulq_f64(vzx0, vzx0);
        const float64x2_t vzx2_1 = vmulq_f64(vzx1, vzx1);
        const float64x2_t vzy2_0 = vmulq_f64(vzy0, vzy0);
        const float64x2_t vzy2_1 = vmulq_f64(vzy1, vzy1);
        const float64x2_t vmag0 = vaddq_f64(vzx2_0, vzy2_0);
        const float64x2_t vmag1 = vaddq_f64(vzx2_1, vzy2_1);
        if (!ambos_u64(vandq_u64(vcltq_f64(vmag0, vr2), vcltq_f64(vmag1, vr2)))) break;
        float64x2_t vdx0 = vsubq_f64(vzx2_0, vzy2_0);
        float64x2_t vdx1 = vsubq_f64(vzx2_1, vzy2_1);
        if (q->abs_tx) { vdx0 = vabsq_f64(vdx0); vdx1 = vabsq_f64(vdx1); }
        const float64x2_t vtx0 = vaddq_f64(vdx0, vcx0);
        const float64x2_t vtx1 = vaddq_f64(vdx1, vcx1);
        const float64x2_t vzye0 = q->abs_zy ? vabsq_f64(vzy0) : vzy0;
        const float64x2_t vzye1 = q->abs_zy ? vabsq_f64(vzy1) : vzy1;
        float64x2_t vp0 = vmulq_f64(vmulq_f64(vzx0, vzye0), vkxy);
        float64x2_t vp1 = vmulq_f64(vmulq_f64(vzx1, vzye1), vkxy);
        if (q->abs_ty) { vp0 = vabsq_f64(vp0); vp1 = vabsq_f64(vp1); }
        const float64x2_t vty0 = vaddq_f64(vp0, vcy0);
        const float64x2_t vty1 = vaddq_f64(vp1, vcy1);
        const float64x2_t vqx0 = vmulq_f64(vtx0, vkx90);
        const float64x2_t vqx1 = vmulq_f64(vtx1, vkx90);
        const float64x2_t vqy0 = vmulq_f64(vty0, vky90);
        const float64x2_t vqy1 = vmulq_f64(vty1, vky90);
        const uint64x2_t vrango0 = vandq_u64(
            vandq_u64(vcgtq_f64(vqx0, vmenoslim), vcltq_f64(vqx0, vlim)),
            vandq_u64(vcgtq_f64(vqy0, vmenoslim), vcltq_f64(vqy0, vlim)));
        const uint64x2_t vrango1 = vandq_u64(
            vandq_u64(vcgtq_f64(vqx1, vmenoslim), vcltq_f64(vqx1, vlim)),
            vandq_u64(vcgtq_f64(vqy1, vmenoslim), vcltq_f64(vqy1, vlim)));
        if (!ambos_u64(vandq_u64(vrango0, vrango1))) break;
        const float64x2_t vrx0 =
            vaddq_f64(vqx0, vbslq_f64(vcltzq_f64(vqx0), vmenosmedio, vmedio));
        const float64x2_t vrx1 =
            vaddq_f64(vqx1, vbslq_f64(vcltzq_f64(vqx1), vmenosmedio, vmedio));
        const float64x2_t vry0 =
            vaddq_f64(vqy0, vbslq_f64(vcltzq_f64(vqy0), vmenosmedio, vmedio));
        const float64x2_t vry1 =
            vaddq_f64(vqy1, vbslq_f64(vcltzq_f64(vqy1), vmenosmedio, vmedio));
        const int64x2_t kix0 = vcvtq_s64_f64(vrx0);
        const int64x2_t kix1 = vcvtq_s64_f64(vrx1);
        const int64x2_t kiy0 = vcvtq_s64_f64(vry0);
        const int64x2_t kiy1 = vcvtq_s64_f64(vry1);
        const float64x2_t vfx0 = vsubq_f64(vqx0, vcvtq_f64_s64(kix0));
        const float64x2_t vfx1 = vsubq_f64(vqx1, vcvtq_f64_s64(kix1));
        const float64x2_t vfy0 = vsubq_f64(vqy0, vcvtq_f64_s64(kiy0));
        const float64x2_t vfy1 = vsubq_f64(vqy1, vcvtq_f64_s64(kiy1));
        const uint64x2_t vpeligro0 = vandq_u64(
            vandq_u64(vceqq_s64(vandq_s64(kix0, vuno), vuno),
                      vcleq_f64(vabsq_f64(vfx0), vmax)),
            vandq_u64(vceqq_s64(vandq_s64(veorq_s64(kix0, kiy0), vtres), vcero),
                      vcleq_f64(vabsq_f64(vfy0), vmax)));
        const uint64x2_t vpeligro1 = vandq_u64(
            vandq_u64(vceqq_s64(vandq_s64(kix1, vuno), vuno),
                      vcleq_f64(vabsq_f64(vfx1), vmax)),
            vandq_u64(vceqq_s64(vandq_s64(veorq_s64(kix1, kiy1), vtres), vcero),
                      vcleq_f64(vabsq_f64(vfy1), vmax)));
        const uint64x2_t vfijo0 = vandq_u64(
            vceqq_u64(vreinterpretq_u64_f64(vtx0), vreinterpretq_u64_f64(vzx0)),
            vceqq_u64(vreinterpretq_u64_f64(vty0), vreinterpretq_u64_f64(vzy0)));
        const uint64x2_t vfijo1 = vandq_u64(
            vceqq_u64(vreinterpretq_u64_f64(vtx1), vreinterpretq_u64_f64(vzx1)),
            vceqq_u64(vreinterpretq_u64_f64(vty1), vreinterpretq_u64_f64(vzy1)));
        if (alguno_u64(vorrq_u64(vorrq_u64(vpeligro0, vpeligro1),
                                 vorrq_u64(vfijo0, vfijo1))))
            break;
        vzx0 = vtx0;
        vzx1 = vtx1;
        vzy0 = vty0;
        vzy1 = vty1;
        vn0 = vaddq_f64(vn0, vdn);
        vn1 = vaddq_f64(vn1, vdn);
        iter++;
        const uint64x2_t vciclo0 = vandq_u64(
            vceqq_u64(vreinterpretq_u64_f64(vtx0), vsnap_x0),
            vceqq_u64(vreinterpretq_u64_f64(vty0), vsnap_y0));
        const uint64x2_t vciclo1 = vandq_u64(
            vceqq_u64(vreinterpretq_u64_f64(vtx1), vsnap_x1),
            vceqq_u64(vreinterpretq_u64_f64(vty1), vsnap_y1));
        if (alguno_u64(vorrq_u64(vciclo0, vciclo1))) break;
        if (++snap_step >= snap_len) {
            vsnap_x0 = vreinterpretq_u64_f64(vtx0);
            vsnap_x1 = vreinterpretq_u64_f64(vtx1);
            vsnap_y0 = vreinterpretq_u64_f64(vty0);
            vsnap_y1 = vreinterpretq_u64_f64(vty1);
            snap_step = 0;
            if (snap_len < 1024) snap_len <<= 1;
        }
    }
    vst1q_f64(zx, vzx0);
    vst1q_f64(zx + 2, vzx1);
    vst1q_f64(zy, vzy0);
    vst1q_f64(zy + 2, vzy1);
    vst1q_f64(nn, vn0);
    vst1q_f64(nn + 2, vn1);
    return iter;
}

// Núcleo NEON de 4 píxeles (2 × float64x2_t) del bucle cuadrático puro, sin FMA.
static int quad_puro_eval_4_neon(const SimbQuadPuro *q, int reps,
                                 double cx[4], double cy[4], double zx[4], double zy[4],
                                 double nn[4]) {
    const float64x2_t vcx0 = vld1q_f64(cx);
    const float64x2_t vcx1 = vld1q_f64(cx + 2);
    const float64x2_t vcy0 = vld1q_f64(cy);
    const float64x2_t vcy1 = vld1q_f64(cy + 2);
    float64x2_t vzx0 = vld1q_f64(zx);
    float64x2_t vzx1 = vld1q_f64(zx + 2);
    float64x2_t vzy0 = vld1q_f64(zy);
    float64x2_t vzy1 = vld1q_f64(zy + 2);
    float64x2_t vn0 = vld1q_f64(nn);
    float64x2_t vn1 = vld1q_f64(nn + 2);
    const float64x2_t vr2 = vdupq_n_f64(q->r2);
    const float64x2_t vdn = vdupq_n_f64(q->delta_n);
    const float64x2_t vkxy = vdupq_n_f64(q->k_xy);
    uint64x2_t vsnap_x0 = vreinterpretq_u64_f64(vzx0);
    uint64x2_t vsnap_x1 = vreinterpretq_u64_f64(vzx1);
    uint64x2_t vsnap_y0 = vreinterpretq_u64_f64(vzy0);
    uint64x2_t vsnap_y1 = vreinterpretq_u64_f64(vzy1);
    int snap_len = 1, snap_step = 0;
    int iter = 0;
    while (iter < reps) {
        const float64x2_t vzx2_0 = vmulq_f64(vzx0, vzx0);
        const float64x2_t vzx2_1 = vmulq_f64(vzx1, vzx1);
        const float64x2_t vzy2_0 = vmulq_f64(vzy0, vzy0);
        const float64x2_t vzy2_1 = vmulq_f64(vzy1, vzy1);
        const float64x2_t vmag0 = vaddq_f64(vzx2_0, vzy2_0);
        const float64x2_t vmag1 = vaddq_f64(vzx2_1, vzy2_1);
        const uint64x2_t vd0 = q->cond_es_le ? vcleq_f64(vmag0, vr2) : vcltq_f64(vmag0, vr2);
        const uint64x2_t vd1 = q->cond_es_le ? vcleq_f64(vmag1, vr2) : vcltq_f64(vmag1, vr2);
        if (!ambos_u64(vandq_u64(vd0, vd1))) break;
        float64x2_t vdx0 = vsubq_f64(vzx2_0, vzy2_0);
        float64x2_t vdx1 = vsubq_f64(vzx2_1, vzy2_1);
        if (q->abs_tx) { vdx0 = vabsq_f64(vdx0); vdx1 = vabsq_f64(vdx1); }
        const float64x2_t vtx0 = vaddq_f64(vdx0, vcx0);
        const float64x2_t vtx1 = vaddq_f64(vdx1, vcx1);
        const float64x2_t vzye0 = q->abs_zy ? vabsq_f64(vzy0) : vzy0;
        const float64x2_t vzye1 = q->abs_zy ? vabsq_f64(vzy1) : vzy1;
        float64x2_t vp0 = vmulq_f64(vmulq_f64(vzx0, vzye0), vkxy);
        float64x2_t vp1 = vmulq_f64(vmulq_f64(vzx1, vzye1), vkxy);
        if (q->abs_ty) { vp0 = vabsq_f64(vp0); vp1 = vabsq_f64(vp1); }
        const float64x2_t vty0 = vaddq_f64(vp0, vcy0);
        const float64x2_t vty1 = vaddq_f64(vp1, vcy1);
        const uint64x2_t vfijo0 = vandq_u64(
            vceqq_u64(vreinterpretq_u64_f64(vtx0), vreinterpretq_u64_f64(vzx0)),
            vceqq_u64(vreinterpretq_u64_f64(vty0), vreinterpretq_u64_f64(vzy0)));
        const uint64x2_t vfijo1 = vandq_u64(
            vceqq_u64(vreinterpretq_u64_f64(vtx1), vreinterpretq_u64_f64(vzx1)),
            vceqq_u64(vreinterpretq_u64_f64(vty1), vreinterpretq_u64_f64(vzy1)));
        if (alguno_u64(vorrq_u64(vfijo0, vfijo1))) break;
        vzx0 = vtx0;
        vzx1 = vtx1;
        vzy0 = vty0;
        vzy1 = vty1;
        vn0 = vaddq_f64(vn0, vdn);
        vn1 = vaddq_f64(vn1, vdn);
        iter++;
        const uint64x2_t vciclo0 = vandq_u64(
            vceqq_u64(vreinterpretq_u64_f64(vtx0), vsnap_x0),
            vceqq_u64(vreinterpretq_u64_f64(vty0), vsnap_y0));
        const uint64x2_t vciclo1 = vandq_u64(
            vceqq_u64(vreinterpretq_u64_f64(vtx1), vsnap_x1),
            vceqq_u64(vreinterpretq_u64_f64(vty1), vsnap_y1));
        if (alguno_u64(vorrq_u64(vciclo0, vciclo1))) break;
        if (++snap_step >= snap_len) {
            vsnap_x0 = vreinterpretq_u64_f64(vtx0);
            vsnap_x1 = vreinterpretq_u64_f64(vtx1);
            vsnap_y0 = vreinterpretq_u64_f64(vty0);
            vsnap_y1 = vreinterpretq_u64_f64(vty1);
            snap_step = 0;
            if (snap_len < 1024) snap_len <<= 1;
        }
    }
    vst1q_f64(zx, vzx0);
    vst1q_f64(zx + 2, vzx1);
    vst1q_f64(zy, vzy0);
    vst1q_f64(zy + 2, vzy1);
    vst1q_f64(nn, vn0);
    vst1q_f64(nn + 2, vn1);
    return iter;
}
#endif  // aarch64

static void rondas_eval_bloque32(const JitRondas *jr, uint32_t x[32], uint32_t y[32]) {
    if (jr->n_segs == 1 && jr->segs[0].solo_quad && jr->segs[0].solo_add && jr->claves) {
        uint32_t P = jr->modulo;
        int R = jr->n_rondas;
        const uint16_t *ks = jr->claves;
#if defined(__ARM_NEON)
        if (jr->pm_b == 12 && jr->pm_c == 3) {
        const uint32x4_t vmask = vdupq_n_u32(4095u);
        const uint32x4_t vPu = vdupq_n_u32(P);
        const uint32x4_t v3 = vdupq_n_u32(3u);
        const int lazy = jr->pm_lazy != 0;
#define PM12_PLIEGUE(t) \
        ((t) = vmlaq_u32(vandq_u32((t), vmask), vshrq_n_u32((t), 12), v3))
#define PM12_RECORTA(t) \
        ((t) = vsubq_u32((t), vandq_u32(vcgeq_u32((t), vPu), vPu)))
        for (int blk = 0; blk < 32; blk += 16) {
            uint32x4_t x0 = vld1q_u32(x + blk + 0),  y0 = vld1q_u32(y + blk + 0);
            uint32x4_t x1 = vld1q_u32(x + blk + 4),  y1 = vld1q_u32(y + blk + 4);
            uint32x4_t x2 = vld1q_u32(x + blk + 8),  y2 = vld1q_u32(y + blk + 8);
            uint32x4_t x3 = vld1q_u32(x + blk + 12), y3 = vld1q_u32(y + blk + 12);
            int r = 0;
            if (lazy) {
                // Reducción perezosa: [0, B] con B < 2P se mantiene cerrado sin
                // clamp por ronda; el desenrollado 2× evita los intercambios.
                for (; r + 1 < R; r += 2) {
                    uint32x4_t vk = vdupq_n_u32((uint32_t)ks[r]);
                    uint32x4_t t0 = vmlaq_u32(vaddq_u32(x0, vk), y0, y0);
                    uint32x4_t t1 = vmlaq_u32(vaddq_u32(x1, vk), y1, y1);
                    uint32x4_t t2 = vmlaq_u32(vaddq_u32(x2, vk), y2, y2);
                    uint32x4_t t3 = vmlaq_u32(vaddq_u32(x3, vk), y3, y3);
                    PM12_PLIEGUE(t0); PM12_PLIEGUE(t1);
                    PM12_PLIEGUE(t2); PM12_PLIEGUE(t3);
                    PM12_PLIEGUE(t0); PM12_PLIEGUE(t1);
                    PM12_PLIEGUE(t2); PM12_PLIEGUE(t3);
                    vk = vdupq_n_u32((uint32_t)ks[r + 1]);
                    uint32x4_t u0 = vmlaq_u32(vaddq_u32(y0, vk), t0, t0);
                    uint32x4_t u1 = vmlaq_u32(vaddq_u32(y1, vk), t1, t1);
                    uint32x4_t u2 = vmlaq_u32(vaddq_u32(y2, vk), t2, t2);
                    uint32x4_t u3 = vmlaq_u32(vaddq_u32(y3, vk), t3, t3);
                    PM12_PLIEGUE(u0); PM12_PLIEGUE(u1);
                    PM12_PLIEGUE(u2); PM12_PLIEGUE(u3);
                    PM12_PLIEGUE(u0); PM12_PLIEGUE(u1);
                    PM12_PLIEGUE(u2); PM12_PLIEGUE(u3);
                    x0 = t0; y0 = u0;
                    x1 = t1; y1 = u1;
                    x2 = t2; y2 = u2;
                    x3 = t3; y3 = u3;
                }
                if (r < R) {
                    uint32x4_t vk = vdupq_n_u32((uint32_t)ks[r]);
                    uint32x4_t t0 = vmlaq_u32(vaddq_u32(x0, vk), y0, y0);
                    uint32x4_t t1 = vmlaq_u32(vaddq_u32(x1, vk), y1, y1);
                    uint32x4_t t2 = vmlaq_u32(vaddq_u32(x2, vk), y2, y2);
                    uint32x4_t t3 = vmlaq_u32(vaddq_u32(x3, vk), y3, y3);
                    PM12_PLIEGUE(t0); PM12_PLIEGUE(t1);
                    PM12_PLIEGUE(t2); PM12_PLIEGUE(t3);
                    PM12_PLIEGUE(t0); PM12_PLIEGUE(t1);
                    PM12_PLIEGUE(t2); PM12_PLIEGUE(t3);
                    x0 = y0; y0 = t0;
                    x1 = y1; y1 = t1;
                    x2 = y2; y2 = t2;
                    x3 = y3; y3 = t3;
                }
                PM12_RECORTA(x0); PM12_RECORTA(y0);
                PM12_RECORTA(x1); PM12_RECORTA(y1);
                PM12_RECORTA(x2); PM12_RECORTA(y2);
                PM12_RECORTA(x3); PM12_RECORTA(y3);
            } else {
                for (; r < R; r++) {
                    uint32x4_t vk = vdupq_n_u32((uint32_t)ks[r]);
                    uint32x4_t t0 = vmlaq_u32(vaddq_u32(x0, vk), y0, y0);
                    uint32x4_t t1 = vmlaq_u32(vaddq_u32(x1, vk), y1, y1);
                    uint32x4_t t2 = vmlaq_u32(vaddq_u32(x2, vk), y2, y2);
                    uint32x4_t t3 = vmlaq_u32(vaddq_u32(x3, vk), y3, y3);
                    PM12_PLIEGUE(t0); PM12_PLIEGUE(t1);
                    PM12_PLIEGUE(t2); PM12_PLIEGUE(t3);
                    PM12_PLIEGUE(t0); PM12_PLIEGUE(t1);
                    PM12_PLIEGUE(t2); PM12_PLIEGUE(t3);
                    PM12_RECORTA(t0); PM12_RECORTA(t1);
                    PM12_RECORTA(t2); PM12_RECORTA(t3);
                    x0 = y0; y0 = t0;
                    x1 = y1; y1 = t1;
                    x2 = y2; y2 = t2;
                    x3 = y3; y3 = t3;
                }
            }
            vst1q_u32(x + blk + 0, x0);  vst1q_u32(y + blk + 0, y0);
            vst1q_u32(x + blk + 4, x1);  vst1q_u32(y + blk + 4, y1);
            vst1q_u32(x + blk + 8, x2);  vst1q_u32(y + blk + 8, y2);
            vst1q_u32(x + blk + 12, x3); vst1q_u32(y + blk + 12, y3);
        }
#undef PM12_PLIEGUE
#undef PM12_RECORTA
        return;
    }
    if (P <= 4096) {
        const float32x4_t vinv = vdupq_n_f32(jr->inv_p_f);
        const uint32x4_t vPu = vdupq_n_u32(P);
        const int32x4_t vPs = vdupq_n_s32((int32_t)P);
        for (int blk = 0; blk < 32; blk += 16) {
            uint32x4_t x0 = vld1q_u32(x + blk + 0),  y0 = vld1q_u32(y + blk + 0);
            uint32x4_t x1 = vld1q_u32(x + blk + 4),  y1 = vld1q_u32(y + blk + 4);
            uint32x4_t x2 = vld1q_u32(x + blk + 8),  y2 = vld1q_u32(y + blk + 8);
            uint32x4_t x3 = vld1q_u32(x + blk + 12), y3 = vld1q_u32(y + blk + 12);
            for (int r = 0; r < R; r++) {
                uint32x4_t vk = vdupq_n_u32((uint32_t)ks[r]);
                uint32x4_t t0 = vmlaq_u32(vaddq_u32(x0, vk), y0, y0);
                uint32x4_t t1 = vmlaq_u32(vaddq_u32(x1, vk), y1, y1);
                uint32x4_t t2 = vmlaq_u32(vaddq_u32(x2, vk), y2, y2);
                uint32x4_t t3 = vmlaq_u32(vaddq_u32(x3, vk), y3, y3);
                uint32x4_t q0 = vcvtq_u32_f32(vmulq_f32(vcvtq_f32_u32(t0), vinv));
                uint32x4_t q1 = vcvtq_u32_f32(vmulq_f32(vcvtq_f32_u32(t1), vinv));
                uint32x4_t q2 = vcvtq_u32_f32(vmulq_f32(vcvtq_f32_u32(t2), vinv));
                uint32x4_t q3 = vcvtq_u32_f32(vmulq_f32(vcvtq_f32_u32(t3), vinv));
                int32x4_t r0 = vreinterpretq_s32_u32(vmlsq_u32(t0, q0, vPu));
                int32x4_t r1 = vreinterpretq_s32_u32(vmlsq_u32(t1, q1, vPu));
                int32x4_t r2 = vreinterpretq_s32_u32(vmlsq_u32(t2, q2, vPu));
                int32x4_t r3 = vreinterpretq_s32_u32(vmlsq_u32(t3, q3, vPu));
                r0 = vaddq_s32(r0, vandq_s32(vreinterpretq_s32_u32(vcltzq_s32(r0)), vPs));
                r1 = vaddq_s32(r1, vandq_s32(vreinterpretq_s32_u32(vcltzq_s32(r1)), vPs));
                r2 = vaddq_s32(r2, vandq_s32(vreinterpretq_s32_u32(vcltzq_s32(r2)), vPs));
                r3 = vaddq_s32(r3, vandq_s32(vreinterpretq_s32_u32(vcltzq_s32(r3)), vPs));
                x0 = y0; y0 = vreinterpretq_u32_s32(r0);
                x1 = y1; y1 = vreinterpretq_u32_s32(r1);
                x2 = y2; y2 = vreinterpretq_u32_s32(r2);
                x3 = y3; y3 = vreinterpretq_u32_s32(r3);
            }
            vst1q_u32(x + blk + 0, x0);  vst1q_u32(y + blk + 0, y0);
            vst1q_u32(x + blk + 4, x1);  vst1q_u32(y + blk + 4, y1);
            vst1q_u32(x + blk + 8, x2);  vst1q_u32(y + blk + 8, y2);
            vst1q_u32(x + blk + 12, x3); vst1q_u32(y + blk + 12, y3);
        }
        return;
    }
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        if (jr->pm_b > 0 && __builtin_cpu_supports("avx2")) {
            rondas_eval_bloque32_pm_avx2(jr, x, y);
            return;
        }
        if (P <= 4096 && __builtin_cpu_supports("avx2")) {
            rondas_eval_bloque32_avx2(jr, x, y);
            return;
        }
#endif
        uint32_t M = jr->barrett_m;
        for (int r = 0; r < R; r++) {
            uint32_t k = (uint32_t)ks[r];
            for (int i = 0; i < 32; i++) {
                uint32_t yi = y[i];
                uint32_t t = x[i] + yi * yi + k;
                uint32_t q = (uint32_t)(((uint64_t)t * (uint64_t)M) >> 32);
                int32_t rem = (int32_t)(t - q * P);
                if (rem < 0) rem += (int32_t)P;
                x[i] = yi;
                y[i] = (uint32_t)rem;
            }
        }
        return;
    }
    // Respaldo multisegmento portátil: admite rondas cuadráticas/lineales y
    // mezcla por suma o XOR con módulo primo o potencia de 2.
    const RondaKC *kc = jr->kc;
    const uint8_t *fl = jr->flags;
    for (int s = 0; s < jr->n_segs; s++) {
        const RondaSeg *seg = &jr->segs[s];
        uint32_t P = seg->modulo;
        if (s > 0 && P < jr->segs[s - 1].modulo) {
            for (int i = 0; i < 32; i++) { x[i] %= P; y[i] %= P; }
        }
        if (seg->es_pow2) {
            uint32_t mask = P - 1u;
            for (int r = seg->ini; r < seg->fin; r++) {
                uint8_t f = fl[r];
                uint32_t k = (uint32_t)kc[r].k;
                uint32_t c = (uint32_t)kc[r].c;
                int es_lin = (f & RONDA_FLAG_LIN) != 0;
                int es_xor = (f & RONDA_FLAG_XOR) != 0;
                for (int i = 0; i < 32; i++) {
                    uint32_t yi = y[i];
                    uint32_t val = (es_lin ? yi * c : yi * yi) + k;
                    uint32_t nxt = (es_xor ? (x[i] ^ val) : (x[i] + val)) & mask;
                    x[i] = yi;
                    y[i] = nxt;
                }
            }
        } else {
            uint32_t M = seg->barrett_m;
            for (int r = seg->ini; r < seg->fin; r++) {
                uint8_t f = fl[r];
                uint32_t k = (uint32_t)kc[r].k;
                uint32_t c = (uint32_t)kc[r].c;
                int es_lin = (f & RONDA_FLAG_LIN) != 0;
                int es_xor = (f & RONDA_FLAG_XOR) != 0;
                for (int i = 0; i < 32; i++) {
                    uint32_t yi = y[i];
                    uint32_t val = (es_lin ? yi * c : yi * yi) + k;
                    uint32_t t = es_xor ? (x[i] ^ val) : (x[i] + val);
                    uint32_t q = (uint32_t)(((uint64_t)t * (uint64_t)M) >> 32);
                    int32_t rem = (int32_t)(t - q * P);
                    if (rem < 0) rem += (int32_t)P;
                    x[i] = yi;
                    y[i] = (uint32_t)rem;
                }
            }
        }
    }
}

#if defined(__ARM_NEON) && defined(__aarch64__)
// Reducción pseudo-Mersenne sin signo de 16 bits en NEON (P = 2^b - c, 8 <= b <= 14).
// Con M = 2^(15 - b), MP = M*P y Mc = M*c, se cumple 2^15 = MP + Mc, de modo que:
//   q1 = vqdmulhq_s16(y, y) = floor(y^2 / 2^15)  (exacto para 0 <= y <= 32767)
//   t  = x + k + y^2 - q1 * MP                   (exacto en uint16 si t_max <= 65535)
//   q2 = t >> b                                  (desplazamiento lógico sin signo)
//   x' = t - q2 * P                              (en [0, B] < 2*P, un clamp final)
#define PASO_PM16_NEON(dx_, sy_, vk_)                                          \
    do {                                                                       \
        uint16x8_t q1_ = vreinterpretq_u16_s16(vqdmulhq_s16(                   \
            vreinterpretq_s16_u16(sy_), vreinterpretq_s16_u16(sy_)));          \
        uint16x8_t t_ = vmlaq_u16(vaddq_u16((dx_), (vk_)), (sy_), (sy_));      \
        t_ = vmlsq_u16(t_, q1_, vMP);                                          \
        uint16x8_t q2_ = vshlq_u16(t_, vneg_b);                                \
        (dx_) = vmlsq_u16(t_, q2_, vP);                                        \
    } while (0)

#define PASO_PM16_NEON_B(dx_, sy_, vk_, B_)                                    \
    do {                                                                       \
        uint16x8_t q1_ = vreinterpretq_u16_s16(vqdmulhq_s16(                   \
            vreinterpretq_s16_u16(sy_), vreinterpretq_s16_u16(sy_)));          \
        uint16x8_t t_ = vmlaq_u16(vaddq_u16((dx_), (vk_)), (sy_), (sy_));      \
        t_ = vmlsq_u16(t_, q1_, vMP);                                          \
        uint16x8_t q2_ = vshrq_n_u16(t_, (B_));                                \
        (dx_) = vmlsq_u16(t_, q2_, vP);                                        \
    } while (0)

// 64 píxeles en paralelo en 8 vectores NEON de uint16, ejecutando [r0, r1)
// (r1 - r0 par) con desenrollado 2x sin copias de intercambio.
static void rondas_pm16_bloque64_neon(const JitRondas *jr, uint16_t *bx, uint16_t *by,
                                      int r0, int r1) {
    const uint16_t *ks = jr->claves;
    const uint16x8_t vMP = vdupq_n_u16(jr->pm16_mp);
    const uint16x8_t vP = vdupq_n_u16((uint16_t)jr->modulo);
    const int16x8_t vneg_b = vdupq_n_s16((int16_t)(-(int)jr->pm_b));

    uint16x8_t vx0 = vld1q_u16(bx + 0),  vy0 = vld1q_u16(by + 0);
    uint16x8_t vx1 = vld1q_u16(bx + 8),  vy1 = vld1q_u16(by + 8);
    uint16x8_t vx2 = vld1q_u16(bx + 16), vy2 = vld1q_u16(by + 16);
    uint16x8_t vx3 = vld1q_u16(bx + 24), vy3 = vld1q_u16(by + 24);
    uint16x8_t vx4 = vld1q_u16(bx + 32), vy4 = vld1q_u16(by + 32);
    uint16x8_t vx5 = vld1q_u16(bx + 40), vy5 = vld1q_u16(by + 40);
    uint16x8_t vx6 = vld1q_u16(bx + 48), vy6 = vld1q_u16(by + 48);
    uint16x8_t vx7 = vld1q_u16(bx + 56), vy7 = vld1q_u16(by + 56);

    for (int r = r0; r < r1; r += 2) {
        uint16x8_t vk = vdupq_n_u16(ks[r]);
        PASO_PM16_NEON(vx0, vy0, vk);
        PASO_PM16_NEON(vx1, vy1, vk);
        PASO_PM16_NEON(vx2, vy2, vk);
        PASO_PM16_NEON(vx3, vy3, vk);
        PASO_PM16_NEON(vx4, vy4, vk);
        PASO_PM16_NEON(vx5, vy5, vk);
        PASO_PM16_NEON(vx6, vy6, vk);
        PASO_PM16_NEON(vx7, vy7, vk);

        vk = vdupq_n_u16(ks[r + 1]);
        PASO_PM16_NEON(vy0, vx0, vk);
        PASO_PM16_NEON(vy1, vx1, vk);
        PASO_PM16_NEON(vy2, vx2, vk);
        PASO_PM16_NEON(vy3, vx3, vk);
        PASO_PM16_NEON(vy4, vx4, vk);
        PASO_PM16_NEON(vy5, vx5, vk);
        PASO_PM16_NEON(vy6, vx6, vk);
        PASO_PM16_NEON(vy7, vx7, vk);
    }

    vst1q_u16(bx + 0, vx0);  vst1q_u16(by + 0, vy0);
    vst1q_u16(bx + 8, vx1);  vst1q_u16(by + 8, vy1);
    vst1q_u16(bx + 16, vx2); vst1q_u16(by + 16, vy2);
    vst1q_u16(bx + 24, vx3); vst1q_u16(by + 24, vy3);
    vst1q_u16(bx + 32, vx4); vst1q_u16(by + 32, vy4);
    vst1q_u16(bx + 40, vx5); vst1q_u16(by + 40, vy5);
    vst1q_u16(bx + 48, vx6); vst1q_u16(by + 48, vy6);
    vst1q_u16(bx + 56, vx7); vst1q_u16(by + 56, vy7);
}

// 72 píxeles por bloque: 64 en NEON (PM16) + 8 carriles escalares en la unidad
// de enteros por tablas sq/red en L1D, intercalados 4+4 para ocultar latencia.
// La mezcla de NEON con escalares en tablas L1D y el esqueleto cruzado 2× son
// ideas de BoquitaPDF (MIT, AlekJulM, src/pgb_ps.c). Ver CREDITOS.md.
static void rondas_pm16_mixto72_neon(const JitRondas *jr, uint16_t *bx, uint16_t *by,
                                     int r0, int r1) {
    const uint16_t *ks = jr->claves;
    const uint16_t *sq = jr->pm16_sq;
    const uint16_t *red = jr->pm16_red;
    const uint16x8_t vMP = vdupq_n_u16(jr->pm16_mp);
    const uint16x8_t vP = vdupq_n_u16((uint16_t)jr->modulo);
    const int16x8_t vneg_b = vdupq_n_s16((int16_t)(-(int)jr->pm_b));

    uint16x8_t vx0 = vld1q_u16(bx + 0),  vy0 = vld1q_u16(by + 0);
    uint16x8_t vx1 = vld1q_u16(bx + 8),  vy1 = vld1q_u16(by + 8);
    uint16x8_t vx2 = vld1q_u16(bx + 16), vy2 = vld1q_u16(by + 16);
    uint16x8_t vx3 = vld1q_u16(bx + 24), vy3 = vld1q_u16(by + 24);
    uint16x8_t vx4 = vld1q_u16(bx + 32), vy4 = vld1q_u16(by + 32);
    uint16x8_t vx5 = vld1q_u16(bx + 40), vy5 = vld1q_u16(by + 40);
    uint16x8_t vx6 = vld1q_u16(bx + 48), vy6 = vld1q_u16(by + 48);
    uint16x8_t vx7 = vld1q_u16(bx + 56), vy7 = vld1q_u16(by + 56);

    uint32_t sx0 = bx[64], sy0 = by[64];
    uint32_t sx1 = bx[65], sy1 = by[65];
    uint32_t sx2 = bx[66], sy2 = by[66];
    uint32_t sx3 = bx[67], sy3 = by[67];
    uint32_t sx4 = bx[68], sy4 = by[68];
    uint32_t sx5 = bx[69], sy5 = by[69];
    uint32_t sx6 = bx[70], sy6 = by[70];
    uint32_t sx7 = bx[71], sy7 = by[71];

    for (int r = r0; r < r1; r += 2) {
        uint32_t kr = ks[r];
        uint16x8_t vk = vdupq_n_u16((uint16_t)kr);
        PASO_PM16_NEON(vx0, vy0, vk);
        PASO_PM16_NEON(vx1, vy1, vk);
        PASO_PM16_NEON(vx2, vy2, vk);
        PASO_PM16_NEON(vx3, vy3, vk);
        sx0 = red[sx0 + kr + sq[sy0]];
        sx1 = red[sx1 + kr + sq[sy1]];
        sx2 = red[sx2 + kr + sq[sy2]];
        sx3 = red[sx3 + kr + sq[sy3]];
        PASO_PM16_NEON(vx4, vy4, vk);
        PASO_PM16_NEON(vx5, vy5, vk);
        PASO_PM16_NEON(vx6, vy6, vk);
        PASO_PM16_NEON(vx7, vy7, vk);
        sx4 = red[sx4 + kr + sq[sy4]];
        sx5 = red[sx5 + kr + sq[sy5]];
        sx6 = red[sx6 + kr + sq[sy6]];
        sx7 = red[sx7 + kr + sq[sy7]];

        kr = ks[r + 1];
        vk = vdupq_n_u16((uint16_t)kr);
        PASO_PM16_NEON(vy0, vx0, vk);
        PASO_PM16_NEON(vy1, vx1, vk);
        PASO_PM16_NEON(vy2, vx2, vk);
        PASO_PM16_NEON(vy3, vx3, vk);
        sy0 = red[sy0 + kr + sq[sx0]];
        sy1 = red[sy1 + kr + sq[sx1]];
        sy2 = red[sy2 + kr + sq[sx2]];
        sy3 = red[sy3 + kr + sq[sx3]];
        PASO_PM16_NEON(vy4, vx4, vk);
        PASO_PM16_NEON(vy5, vx5, vk);
        PASO_PM16_NEON(vy6, vx6, vk);
        PASO_PM16_NEON(vy7, vx7, vk);
        sy4 = red[sy4 + kr + sq[sx4]];
        sy5 = red[sy5 + kr + sq[sx5]];
        sy6 = red[sy6 + kr + sq[sx6]];
        sy7 = red[sy7 + kr + sq[sx7]];
    }

    vst1q_u16(bx + 0, vx0);  vst1q_u16(by + 0, vy0);
    vst1q_u16(bx + 8, vx1);  vst1q_u16(by + 8, vy1);
    vst1q_u16(bx + 16, vx2); vst1q_u16(by + 16, vy2);
    vst1q_u16(bx + 24, vx3); vst1q_u16(by + 24, vy3);
    vst1q_u16(bx + 32, vx4); vst1q_u16(by + 32, vy4);
    vst1q_u16(bx + 40, vx5); vst1q_u16(by + 40, vy5);
    vst1q_u16(bx + 48, vx6); vst1q_u16(by + 48, vy6);
    vst1q_u16(bx + 56, vx7); vst1q_u16(by + 56, vy7);
    bx[64] = (uint16_t)sx0; by[64] = (uint16_t)sy0;
    bx[65] = (uint16_t)sx1; by[65] = (uint16_t)sy1;
    bx[66] = (uint16_t)sx2; by[66] = (uint16_t)sy2;
    bx[67] = (uint16_t)sx3; by[67] = (uint16_t)sy3;
    bx[68] = (uint16_t)sx4; by[68] = (uint16_t)sy4;
    bx[69] = (uint16_t)sx5; by[69] = (uint16_t)sy5;
    bx[70] = (uint16_t)sx6; by[70] = (uint16_t)sy6;
    bx[71] = (uint16_t)sx7; by[71] = (uint16_t)sy7;
}

// 96 píxeles (12 vectores NEON) especializados para pm_b == 12 (p. ej. P = 4093):
// desplazamiento lógico inmediato sin registro vneg_b, 29/32 registros NEON sin spills.
static void rondas_pm16_bloque96_b12_neon(const JitRondas *jr, uint16_t *bx, uint16_t *by,
                                          int r0, int r1) {
    const uint16_t *ks = jr->claves;
    const uint16x8_t vMP = vdupq_n_u16(jr->pm16_mp);
    const uint16x8_t vP = vdupq_n_u16((uint16_t)jr->modulo);

    uint16x8_t vx0  = vld1q_u16(bx + 0),  vy0  = vld1q_u16(by + 0);
    uint16x8_t vx1  = vld1q_u16(bx + 8),  vy1  = vld1q_u16(by + 8);
    uint16x8_t vx2  = vld1q_u16(bx + 16), vy2  = vld1q_u16(by + 16);
    uint16x8_t vx3  = vld1q_u16(bx + 24), vy3  = vld1q_u16(by + 24);
    uint16x8_t vx4  = vld1q_u16(bx + 32), vy4  = vld1q_u16(by + 32);
    uint16x8_t vx5  = vld1q_u16(bx + 40), vy5  = vld1q_u16(by + 40);
    uint16x8_t vx6  = vld1q_u16(bx + 48), vy6  = vld1q_u16(by + 48);
    uint16x8_t vx7  = vld1q_u16(bx + 56), vy7  = vld1q_u16(by + 56);
    uint16x8_t vx8  = vld1q_u16(bx + 64), vy8  = vld1q_u16(by + 64);
    uint16x8_t vx9  = vld1q_u16(bx + 72), vy9  = vld1q_u16(by + 72);
    uint16x8_t vx10 = vld1q_u16(bx + 80), vy10 = vld1q_u16(by + 80);
    uint16x8_t vx11 = vld1q_u16(bx + 88), vy11 = vld1q_u16(by + 88);

    for (int r = r0; r < r1; r += 2) {
        uint16x8_t vk = vdupq_n_u16(ks[r]);
        PASO_PM16_NEON_B(vx0,  vy0,  vk, 12);
        PASO_PM16_NEON_B(vx1,  vy1,  vk, 12);
        PASO_PM16_NEON_B(vx2,  vy2,  vk, 12);
        PASO_PM16_NEON_B(vx3,  vy3,  vk, 12);
        PASO_PM16_NEON_B(vx4,  vy4,  vk, 12);
        PASO_PM16_NEON_B(vx5,  vy5,  vk, 12);
        PASO_PM16_NEON_B(vx6,  vy6,  vk, 12);
        PASO_PM16_NEON_B(vx7,  vy7,  vk, 12);
        PASO_PM16_NEON_B(vx8,  vy8,  vk, 12);
        PASO_PM16_NEON_B(vx9,  vy9,  vk, 12);
        PASO_PM16_NEON_B(vx10, vy10, vk, 12);
        PASO_PM16_NEON_B(vx11, vy11, vk, 12);

        vk = vdupq_n_u16(ks[r + 1]);
        PASO_PM16_NEON_B(vy0,  vx0,  vk, 12);
        PASO_PM16_NEON_B(vy1,  vx1,  vk, 12);
        PASO_PM16_NEON_B(vy2,  vx2,  vk, 12);
        PASO_PM16_NEON_B(vy3,  vx3,  vk, 12);
        PASO_PM16_NEON_B(vy4,  vx4,  vk, 12);
        PASO_PM16_NEON_B(vy5,  vx5,  vk, 12);
        PASO_PM16_NEON_B(vy6,  vx6,  vk, 12);
        PASO_PM16_NEON_B(vy7,  vx7,  vk, 12);
        PASO_PM16_NEON_B(vy8,  vx8,  vk, 12);
        PASO_PM16_NEON_B(vy9,  vx9,  vk, 12);
        PASO_PM16_NEON_B(vy10, vx10, vk, 12);
        PASO_PM16_NEON_B(vy11, vx11, vk, 12);
    }

    vst1q_u16(bx + 0,  vx0);  vst1q_u16(by + 0,  vy0);
    vst1q_u16(bx + 8,  vx1);  vst1q_u16(by + 8,  vy1);
    vst1q_u16(bx + 16, vx2);  vst1q_u16(by + 16, vy2);
    vst1q_u16(bx + 24, vx3);  vst1q_u16(by + 24, vy3);
    vst1q_u16(bx + 32, vx4);  vst1q_u16(by + 32, vy4);
    vst1q_u16(bx + 40, vx5);  vst1q_u16(by + 40, vy5);
    vst1q_u16(bx + 48, vx6);  vst1q_u16(by + 48, vy6);
    vst1q_u16(bx + 56, vx7);  vst1q_u16(by + 56, vy7);
    vst1q_u16(bx + 64, vx8);  vst1q_u16(by + 64, vy8);
    vst1q_u16(bx + 72, vx9);  vst1q_u16(by + 72, vy9);
    vst1q_u16(bx + 80, vx10); vst1q_u16(by + 80, vy10);
    vst1q_u16(bx + 88, vx11); vst1q_u16(by + 88, vy11);
}

// 100 píxeles por bloque para pm_b == 12: 96 en 12 vectores NEON + 4 carriles
// escalares en L1D sin spills de GPR; 1000 px por fila dividen exacto en 10x100.
// Como arriba, la mezcla NEON + escalares en L1D es de BoquitaPDF (MIT,
// AlekJulM, src/pgb_ps.c). Ver CREDITOS.md.
static void rondas_pm16_mixto100_b12_neon(const JitRondas *jr, uint16_t *bx, uint16_t *by,
                                          int r0, int r1) {
    const uint16_t *ks = jr->claves;
    const uint16_t *sq = jr->pm16_sq;
    const uint16_t *red = jr->pm16_red;
    const uint16x8_t vMP = vdupq_n_u16(jr->pm16_mp);
    const uint16x8_t vP = vdupq_n_u16((uint16_t)jr->modulo);

    uint16x8_t vx0  = vld1q_u16(bx + 0),  vy0  = vld1q_u16(by + 0);
    uint16x8_t vx1  = vld1q_u16(bx + 8),  vy1  = vld1q_u16(by + 8);
    uint16x8_t vx2  = vld1q_u16(bx + 16), vy2  = vld1q_u16(by + 16);
    uint16x8_t vx3  = vld1q_u16(bx + 24), vy3  = vld1q_u16(by + 24);
    uint16x8_t vx4  = vld1q_u16(bx + 32), vy4  = vld1q_u16(by + 32);
    uint16x8_t vx5  = vld1q_u16(bx + 40), vy5  = vld1q_u16(by + 40);
    uint16x8_t vx6  = vld1q_u16(bx + 48), vy6  = vld1q_u16(by + 48);
    uint16x8_t vx7  = vld1q_u16(bx + 56), vy7  = vld1q_u16(by + 56);
    uint16x8_t vx8  = vld1q_u16(bx + 64), vy8  = vld1q_u16(by + 64);
    uint16x8_t vx9  = vld1q_u16(bx + 72), vy9  = vld1q_u16(by + 72);
    uint16x8_t vx10 = vld1q_u16(bx + 80), vy10 = vld1q_u16(by + 80);
    uint16x8_t vx11 = vld1q_u16(bx + 88), vy11 = vld1q_u16(by + 88);

    uint32_t sx0 = bx[96], sy0 = by[96];
    uint32_t sx1 = bx[97], sy1 = by[97];
    uint32_t sx2 = bx[98], sy2 = by[98];
    uint32_t sx3 = bx[99], sy3 = by[99];

    for (int r = r0; r < r1; r += 2) {
        uint32_t kr = ks[r];
        uint16x8_t vk = vdupq_n_u16((uint16_t)kr);
        PASO_PM16_NEON_B(vx0,  vy0,  vk, 12);
        PASO_PM16_NEON_B(vx1,  vy1,  vk, 12);
        PASO_PM16_NEON_B(vx2,  vy2,  vk, 12);
        sx0 = red[sx0 + kr + sq[sy0]];
        PASO_PM16_NEON_B(vx3,  vy3,  vk, 12);
        PASO_PM16_NEON_B(vx4,  vy4,  vk, 12);
        PASO_PM16_NEON_B(vx5,  vy5,  vk, 12);
        sx1 = red[sx1 + kr + sq[sy1]];
        PASO_PM16_NEON_B(vx6,  vy6,  vk, 12);
        PASO_PM16_NEON_B(vx7,  vy7,  vk, 12);
        PASO_PM16_NEON_B(vx8,  vy8,  vk, 12);
        sx2 = red[sx2 + kr + sq[sy2]];
        PASO_PM16_NEON_B(vx9,  vy9,  vk, 12);
        PASO_PM16_NEON_B(vx10, vy10, vk, 12);
        PASO_PM16_NEON_B(vx11, vy11, vk, 12);
        sx3 = red[sx3 + kr + sq[sy3]];

        kr = ks[r + 1];
        vk = vdupq_n_u16((uint16_t)kr);
        PASO_PM16_NEON_B(vy0,  vx0,  vk, 12);
        PASO_PM16_NEON_B(vy1,  vx1,  vk, 12);
        PASO_PM16_NEON_B(vy2,  vx2,  vk, 12);
        sy0 = red[sy0 + kr + sq[sx0]];
        PASO_PM16_NEON_B(vy3,  vx3,  vk, 12);
        PASO_PM16_NEON_B(vy4,  vx4,  vk, 12);
        PASO_PM16_NEON_B(vy5,  vx5,  vk, 12);
        sy1 = red[sy1 + kr + sq[sx1]];
        PASO_PM16_NEON_B(vy6,  vx6,  vk, 12);
        PASO_PM16_NEON_B(vy7,  vx7,  vk, 12);
        PASO_PM16_NEON_B(vy8,  vx8,  vk, 12);
        sy2 = red[sy2 + kr + sq[sx2]];
        PASO_PM16_NEON_B(vy9,  vx9,  vk, 12);
        PASO_PM16_NEON_B(vy10, vx10, vk, 12);
        PASO_PM16_NEON_B(vy11, vx11, vk, 12);
        sy3 = red[sy3 + kr + sq[sx3]];
    }

    vst1q_u16(bx + 0,  vx0);  vst1q_u16(by + 0,  vy0);
    vst1q_u16(bx + 8,  vx1);  vst1q_u16(by + 8,  vy1);
    vst1q_u16(bx + 16, vx2);  vst1q_u16(by + 16, vy2);
    vst1q_u16(bx + 24, vx3);  vst1q_u16(by + 24, vy3);
    vst1q_u16(bx + 32, vx4);  vst1q_u16(by + 32, vy4);
    vst1q_u16(bx + 40, vx5);  vst1q_u16(by + 40, vy5);
    vst1q_u16(bx + 48, vx6);  vst1q_u16(by + 48, vy6);
    vst1q_u16(bx + 56, vx7);  vst1q_u16(by + 56, vy7);
    vst1q_u16(bx + 64, vx8);  vst1q_u16(by + 64, vy8);
    vst1q_u16(bx + 72, vx9);  vst1q_u16(by + 72, vy9);
    vst1q_u16(bx + 80, vx10); vst1q_u16(by + 80, vy10);
    vst1q_u16(bx + 88, vx11); vst1q_u16(by + 88, vy11);
    bx[96] = (uint16_t)sx0; by[96] = (uint16_t)sy0;
    bx[97] = (uint16_t)sx1; by[97] = (uint16_t)sy1;
    bx[98] = (uint16_t)sx2; by[98] = (uint16_t)sy2;
    bx[99] = (uint16_t)sx3; by[99] = (uint16_t)sy3;
}

#undef PASO_PM16_NEON
#undef PASO_PM16_NEON_B

// Barrett exacto en uint16 sin signo para cualquier P en [1025, 4095] (no solo
// pseudo-Mersenne), admitiendo rondas cuadráticas y lineales mezcladas sin
// saltos:
//   m  = es_lin ? c : y
//   h  = floor((y << 3) * m / 2^15) = floor(y*m / 4096)
//   q  = floor((h << 3) * M / 2^15) = floor(h*M / 4096), M = floor(2^24 / P)
//   t  = x + k + y*m - q*P          (exacto en [0, 32767])
//   q2 = floor(t * M2 / 2^15),      M2 = floor(2^15 / P)
//   r  = t - q2*P                   (en [0, 2*P); una resta condicional -> [0, P))
#define PASO_BAR16_NEON(dx_, sy_)                                              \
    do {                                                                       \
        uint16x8_t m_ = vbslq_u16(vis_q, (sy_), vc);                           \
        int16x8_t ys_ = vshlq_n_s16(vreinterpretq_s16_u16(sy_), 3);            \
        int16x8_t h_ = vqdmulhq_s16(ys_, vreinterpretq_s16_u16(m_));           \
        int16x8_t q_ = vqdmulhq_s16(vshlq_n_s16(h_, 3), vM);                   \
        uint16x8_t t_ = vmlaq_u16(vaddq_u16((dx_), vk), (sy_), m_);            \
        t_ = vmlsq_u16(t_, vreinterpretq_u16_s16(q_), vP);                     \
        int16x8_t q2_ = vqdmulhq_s16(vreinterpretq_s16_u16(t_), vM2);          \
        uint16x8_t r_ = vmlsq_u16(t_, vreinterpretq_u16_s16(q2_), vP);         \
        (dx_) = vsubq_u16(r_, vandq_u16(vcgeq_u16(r_, vP), vP));               \
    } while (0)

static void rondas_bar16_bloque64_neon(const RondaSeg *seg, const RondaKC *kc,
                                       const uint8_t *fl, uint16_t *bx, uint16_t *by,
                                       int r0, int r1) {
    const uint16x8_t vP = vdupq_n_u16((uint16_t)seg->modulo);
    const int16x8_t vM = vdupq_n_s16((int16_t)seg->bar16_M);
    const int16x8_t vM2 = vdupq_n_s16((int16_t)seg->bar16_M2);

    uint16x8_t vx0 = vld1q_u16(bx + 0),  vy0 = vld1q_u16(by + 0);
    uint16x8_t vx1 = vld1q_u16(bx + 8),  vy1 = vld1q_u16(by + 8);
    uint16x8_t vx2 = vld1q_u16(bx + 16), vy2 = vld1q_u16(by + 16);
    uint16x8_t vx3 = vld1q_u16(bx + 24), vy3 = vld1q_u16(by + 24);
    uint16x8_t vx4 = vld1q_u16(bx + 32), vy4 = vld1q_u16(by + 32);
    uint16x8_t vx5 = vld1q_u16(bx + 40), vy5 = vld1q_u16(by + 40);
    uint16x8_t vx6 = vld1q_u16(bx + 48), vy6 = vld1q_u16(by + 48);
    uint16x8_t vx7 = vld1q_u16(bx + 56), vy7 = vld1q_u16(by + 56);

    if (seg->bar16_ok == 2) {
        // Variante perezosa (2049 <= P <= 4095): sin clamp por ronda; x, y en [0, 2*P).
#define PASO_BAR16L_NEON(dx_, sy_)                                             \
        do {                                                                   \
            uint16x8_t m_ = vbslq_u16(vis_q, (sy_), vc);                       \
            int16x8_t ys_ = vshlq_n_s16(vreinterpretq_s16_u16(sy_), 2);        \
            int16x8_t h_ = vqdmulhq_s16(ys_, vreinterpretq_s16_u16(m_));       \
            int16x8_t q_ = vqdmulhq_s16(vshlq_n_s16(h_, 2), vM);               \
            uint16x8_t t_ = vmlaq_u16(vaddq_u16((dx_), vk), (sy_), m_);        \
            t_ = vmlsq_u16(t_, vreinterpretq_u16_s16(q_), vP);                 \
            int16x8_t q2_ = vqdmulhq_s16(vreinterpretq_s16_u16(t_), vM2);      \
            (dx_) = vmlsq_u16(t_, vreinterpretq_u16_s16(q2_), vP);             \
        } while (0)
        for (int r = r0; r < r1; r += 2) {
            uint16x8_t vk = vdupq_n_u16(kc[r].k);
            uint16x8_t vc = vdupq_n_u16(kc[r].c);
            uint16x8_t vis_q = vdupq_n_u16((fl[r] & RONDA_FLAG_LIN) ? 0u : 0xFFFFu);
            PASO_BAR16L_NEON(vx0, vy0);
            PASO_BAR16L_NEON(vx1, vy1);
            PASO_BAR16L_NEON(vx2, vy2);
            PASO_BAR16L_NEON(vx3, vy3);
            PASO_BAR16L_NEON(vx4, vy4);
            PASO_BAR16L_NEON(vx5, vy5);
            PASO_BAR16L_NEON(vx6, vy6);
            PASO_BAR16L_NEON(vx7, vy7);

            vk = vdupq_n_u16(kc[r + 1].k);
            vc = vdupq_n_u16(kc[r + 1].c);
            vis_q = vdupq_n_u16((fl[r + 1] & RONDA_FLAG_LIN) ? 0u : 0xFFFFu);
            PASO_BAR16L_NEON(vy0, vx0);
            PASO_BAR16L_NEON(vy1, vx1);
            PASO_BAR16L_NEON(vy2, vx2);
            PASO_BAR16L_NEON(vy3, vx3);
            PASO_BAR16L_NEON(vy4, vx4);
            PASO_BAR16L_NEON(vy5, vx5);
            PASO_BAR16L_NEON(vy6, vx6);
            PASO_BAR16L_NEON(vy7, vx7);
        }
#undef PASO_BAR16L_NEON
    } else {
        for (int r = r0; r < r1; r += 2) {
            uint16x8_t vk = vdupq_n_u16(kc[r].k);
            uint16x8_t vc = vdupq_n_u16(kc[r].c);
            uint16x8_t vis_q = vdupq_n_u16((fl[r] & RONDA_FLAG_LIN) ? 0u : 0xFFFFu);
            PASO_BAR16_NEON(vx0, vy0);
            PASO_BAR16_NEON(vx1, vy1);
            PASO_BAR16_NEON(vx2, vy2);
            PASO_BAR16_NEON(vx3, vy3);
            PASO_BAR16_NEON(vx4, vy4);
            PASO_BAR16_NEON(vx5, vy5);
            PASO_BAR16_NEON(vx6, vy6);
            PASO_BAR16_NEON(vx7, vy7);

            vk = vdupq_n_u16(kc[r + 1].k);
            vc = vdupq_n_u16(kc[r + 1].c);
            vis_q = vdupq_n_u16((fl[r + 1] & RONDA_FLAG_LIN) ? 0u : 0xFFFFu);
            PASO_BAR16_NEON(vy0, vx0);
            PASO_BAR16_NEON(vy1, vx1);
            PASO_BAR16_NEON(vy2, vx2);
            PASO_BAR16_NEON(vy3, vx3);
            PASO_BAR16_NEON(vy4, vx4);
            PASO_BAR16_NEON(vy5, vx5);
            PASO_BAR16_NEON(vy6, vx6);
            PASO_BAR16_NEON(vy7, vx7);
        }
    }

    vst1q_u16(bx + 0, vx0);  vst1q_u16(by + 0, vy0);
    vst1q_u16(bx + 8, vx1);  vst1q_u16(by + 8, vy1);
    vst1q_u16(bx + 16, vx2); vst1q_u16(by + 16, vy2);
    vst1q_u16(bx + 24, vx3); vst1q_u16(by + 24, vy3);
    vst1q_u16(bx + 32, vx4); vst1q_u16(by + 32, vy4);
    vst1q_u16(bx + 40, vx5); vst1q_u16(by + 40, vy5);
    vst1q_u16(bx + 48, vx6); vst1q_u16(by + 48, vy6);
    vst1q_u16(bx + 56, vx7); vst1q_u16(by + 56, vy7);
}
#undef PASO_BAR16_NEON

// Híbrido 72 px (64 NEON Barrett-16 perezoso + 8 escalares en la ALU entera):
// 1008 px/fila dividen exacto en 14×72. En los carriles escalares, con
// bM = floor(2^32/P) y t < 2^26, q <= t/P y rem = t - q*P queda en [0, 2*P)
// sin saltos; un solo clamp al final del segmento deja todo en [0, P).
static void rondas_bar16_lazy_mixto72_neon(const RondaSeg *seg, const RondaKC *kc,
                                           const uint8_t *fl, uint16_t *bx, uint16_t *by,
                                           int r0, int r1) {
    const uint32_t P = seg->modulo;
    const uint32_t bM = (uint32_t)((UINT64_C(1) << 32) / (uint64_t)P);
    const uint16x8_t vP = vdupq_n_u16((uint16_t)P);
    const int16x8_t vM = vdupq_n_s16((int16_t)seg->bar16_M);
    const int16x8_t vM2 = vdupq_n_s16((int16_t)seg->bar16_M2);

    uint16x8_t vx0 = vld1q_u16(bx + 0),  vy0 = vld1q_u16(by + 0);
    uint16x8_t vx1 = vld1q_u16(bx + 8),  vy1 = vld1q_u16(by + 8);
    uint16x8_t vx2 = vld1q_u16(bx + 16), vy2 = vld1q_u16(by + 16);
    uint16x8_t vx3 = vld1q_u16(bx + 24), vy3 = vld1q_u16(by + 24);
    uint16x8_t vx4 = vld1q_u16(bx + 32), vy4 = vld1q_u16(by + 32);
    uint16x8_t vx5 = vld1q_u16(bx + 40), vy5 = vld1q_u16(by + 40);
    uint16x8_t vx6 = vld1q_u16(bx + 48), vy6 = vld1q_u16(by + 48);
    uint16x8_t vx7 = vld1q_u16(bx + 56), vy7 = vld1q_u16(by + 56);

    uint32_t sx0 = bx[64], sy0 = by[64], sx1 = bx[65], sy1 = by[65];
    uint32_t sx2 = bx[66], sy2 = by[66], sx3 = bx[67], sy3 = by[67];
    uint32_t sx4 = bx[68], sy4 = by[68], sx5 = bx[69], sy5 = by[69];
    uint32_t sx6 = bx[70], sy6 = by[70], sx7 = bx[71], sy7 = by[71];

#define PASO_B16L_NEON(dx_, sy_)                                               \
    do {                                                                       \
        uint16x8_t m_ = vbslq_u16(vis_q, (sy_), vc);                           \
        int16x8_t ys_ = vshlq_n_s16(vreinterpretq_s16_u16(sy_), 2);            \
        int16x8_t h_ = vqdmulhq_s16(ys_, vreinterpretq_s16_u16(m_));           \
        int16x8_t q_ = vqdmulhq_s16(vshlq_n_s16(h_, 2), vM);                   \
        uint16x8_t t_ = vmlaq_u16(vaddq_u16((dx_), vk), (sy_), m_);            \
        t_ = vmlsq_u16(t_, vreinterpretq_u16_s16(q_), vP);                     \
        int16x8_t q2_ = vqdmulhq_s16(vreinterpretq_s16_u16(t_), vM2);          \
        (dx_) = vmlsq_u16(t_, vreinterpretq_u16_s16(q2_), vP);                 \
    } while (0)
#define PASO_B16L_SCAL(dx_, sy_)                                               \
    do {                                                                       \
        uint32_t m_ = lin ? cr : (sy_);                                        \
        uint32_t t_ = (dx_) + kr + (sy_) * m_;                                 \
        uint32_t q_ = (uint32_t)(((uint64_t)t_ * (uint64_t)bM) >> 32);         \
        (dx_) = t_ - q_ * P;                                                   \
    } while (0)

    for (int r = r0; r < r1; r += 2) {
        uint32_t kr = kc[r].k, cr = kc[r].c, lin = fl[r] & RONDA_FLAG_LIN;
        uint16x8_t vk = vdupq_n_u16((uint16_t)kr), vc = vdupq_n_u16((uint16_t)cr);
        uint16x8_t vis_q = vdupq_n_u16(lin ? 0u : 0xFFFFu);
        PASO_B16L_NEON(vx0, vy0); PASO_B16L_NEON(vx1, vy1); PASO_B16L_SCAL(sx0, sy0); PASO_B16L_SCAL(sx1, sy1);
        PASO_B16L_NEON(vx2, vy2); PASO_B16L_NEON(vx3, vy3); PASO_B16L_SCAL(sx2, sy2); PASO_B16L_SCAL(sx3, sy3);
        PASO_B16L_NEON(vx4, vy4); PASO_B16L_NEON(vx5, vy5); PASO_B16L_SCAL(sx4, sy4); PASO_B16L_SCAL(sx5, sy5);
        PASO_B16L_NEON(vx6, vy6); PASO_B16L_NEON(vx7, vy7); PASO_B16L_SCAL(sx6, sy6); PASO_B16L_SCAL(sx7, sy7);

        kr = kc[r + 1].k; cr = kc[r + 1].c; lin = fl[r + 1] & RONDA_FLAG_LIN;
        vk = vdupq_n_u16((uint16_t)kr); vc = vdupq_n_u16((uint16_t)cr);
        vis_q = vdupq_n_u16(lin ? 0u : 0xFFFFu);
        PASO_B16L_NEON(vy0, vx0); PASO_B16L_NEON(vy1, vx1); PASO_B16L_SCAL(sy0, sx0); PASO_B16L_SCAL(sy1, sx1);
        PASO_B16L_NEON(vy2, vx2); PASO_B16L_NEON(vy3, vx3); PASO_B16L_SCAL(sy2, sx2); PASO_B16L_SCAL(sy3, sx3);
        PASO_B16L_NEON(vy4, vx4); PASO_B16L_NEON(vy5, vx5); PASO_B16L_SCAL(sy4, sx4); PASO_B16L_SCAL(sy5, sx5);
        PASO_B16L_NEON(vy6, vx6); PASO_B16L_NEON(vy7, vx7); PASO_B16L_SCAL(sy6, sx6); PASO_B16L_SCAL(sy7, sx7);
    }

#undef PASO_B16L_NEON
#undef PASO_B16L_SCAL

    vst1q_u16(bx + 0, vx0);  vst1q_u16(by + 0, vy0);
    vst1q_u16(bx + 8, vx1);  vst1q_u16(by + 8, vy1);
    vst1q_u16(bx + 16, vx2); vst1q_u16(by + 16, vy2);
    vst1q_u16(bx + 24, vx3); vst1q_u16(by + 24, vy3);
    vst1q_u16(bx + 32, vx4); vst1q_u16(by + 32, vy4);
    vst1q_u16(bx + 40, vx5); vst1q_u16(by + 40, vy5);
    vst1q_u16(bx + 48, vx6); vst1q_u16(by + 48, vy6);
    vst1q_u16(bx + 56, vx7); vst1q_u16(by + 56, vy7);
    bx[64] = (uint16_t)sx0; by[64] = (uint16_t)sy0;
    bx[65] = (uint16_t)sx1; by[65] = (uint16_t)sy1;
    bx[66] = (uint16_t)sx2; by[66] = (uint16_t)sy2;
    bx[67] = (uint16_t)sx3; by[67] = (uint16_t)sy3;
    bx[68] = (uint16_t)sx4; by[68] = (uint16_t)sy4;
    bx[69] = (uint16_t)sx5; by[69] = (uint16_t)sy5;
    bx[70] = (uint16_t)sx6; by[70] = (uint16_t)sy6;
    bx[71] = (uint16_t)sx7; by[71] = (uint16_t)sy7;
}

// Rondas módulo potencia de 2 (M = 2^b, b <= 16) mezclando cuadráticas/lineales
// y suma/XOR sin saltos ni máscara por ronda: la aritmética en uint16 preserva
// exactamente los b bits bajos; el enmascarado final &(M-1) cierra el segmento.
#define PASO_POW2_NEON(dx_, sy_)                                               \
    do {                                                                       \
        uint16x8_t m_ = vbslq_u16(vis_q, (sy_), vc);                           \
        uint16x8_t f_ = vmlaq_u16(vk, (sy_), m_);                              \
        (dx_) = vbslq_u16(vis_x, veorq_u16((dx_), f_), vaddq_u16((dx_), f_));  \
    } while (0)

static void rondas_pow2_bloque64_neon(const RondaKC *kc, const uint8_t *fl,
                                      uint16_t *bx, uint16_t *by,
                                      int r0, int r1) {
    uint16x8_t vx0 = vld1q_u16(bx + 0),  vy0 = vld1q_u16(by + 0);
    uint16x8_t vx1 = vld1q_u16(bx + 8),  vy1 = vld1q_u16(by + 8);
    uint16x8_t vx2 = vld1q_u16(bx + 16), vy2 = vld1q_u16(by + 16);
    uint16x8_t vx3 = vld1q_u16(bx + 24), vy3 = vld1q_u16(by + 24);
    uint16x8_t vx4 = vld1q_u16(bx + 32), vy4 = vld1q_u16(by + 32);
    uint16x8_t vx5 = vld1q_u16(bx + 40), vy5 = vld1q_u16(by + 40);
    uint16x8_t vx6 = vld1q_u16(bx + 48), vy6 = vld1q_u16(by + 48);
    uint16x8_t vx7 = vld1q_u16(bx + 56), vy7 = vld1q_u16(by + 56);

    for (int r = r0; r < r1; r += 2) {
        uint8_t f0 = fl[r];
        uint16x8_t vk = vdupq_n_u16(kc[r].k);
        uint16x8_t vc = vdupq_n_u16(kc[r].c);
        uint16x8_t vis_q = vdupq_n_u16((f0 & RONDA_FLAG_LIN) ? 0u : 0xFFFFu);
        uint16x8_t vis_x = vdupq_n_u16((f0 & RONDA_FLAG_XOR) ? 0xFFFFu : 0u);
        PASO_POW2_NEON(vx0, vy0);
        PASO_POW2_NEON(vx1, vy1);
        PASO_POW2_NEON(vx2, vy2);
        PASO_POW2_NEON(vx3, vy3);
        PASO_POW2_NEON(vx4, vy4);
        PASO_POW2_NEON(vx5, vy5);
        PASO_POW2_NEON(vx6, vy6);
        PASO_POW2_NEON(vx7, vy7);

        uint8_t f1 = fl[r + 1];
        vk = vdupq_n_u16(kc[r + 1].k);
        vc = vdupq_n_u16(kc[r + 1].c);
        vis_q = vdupq_n_u16((f1 & RONDA_FLAG_LIN) ? 0u : 0xFFFFu);
        vis_x = vdupq_n_u16((f1 & RONDA_FLAG_XOR) ? 0xFFFFu : 0u);
        PASO_POW2_NEON(vy0, vx0);
        PASO_POW2_NEON(vy1, vx1);
        PASO_POW2_NEON(vy2, vx2);
        PASO_POW2_NEON(vy3, vx3);
        PASO_POW2_NEON(vy4, vx4);
        PASO_POW2_NEON(vy5, vx5);
        PASO_POW2_NEON(vy6, vx6);
        PASO_POW2_NEON(vy7, vx7);
    }

    vst1q_u16(bx + 0, vx0);  vst1q_u16(by + 0, vy0);
    vst1q_u16(bx + 8, vx1);  vst1q_u16(by + 8, vy1);
    vst1q_u16(bx + 16, vx2); vst1q_u16(by + 16, vy2);
    vst1q_u16(bx + 24, vx3); vst1q_u16(by + 24, vy3);
    vst1q_u16(bx + 32, vx4); vst1q_u16(by + 32, vy4);
    vst1q_u16(bx + 40, vx5); vst1q_u16(by + 40, vy5);
    vst1q_u16(bx + 48, vx6); vst1q_u16(by + 48, vy6);
    vst1q_u16(bx + 56, vx7); vst1q_u16(by + 56, vy7);
}

static void rondas_pow2_bloque96_neon(const RondaKC *kc, const uint8_t *fl,
                                      uint16_t *bx, uint16_t *by,
                                      int r0, int r1) {
    uint16x8_t vx0 = vld1q_u16(bx + 0),  vy0 = vld1q_u16(by + 0);
    uint16x8_t vx1 = vld1q_u16(bx + 8),  vy1 = vld1q_u16(by + 8);
    uint16x8_t vx2 = vld1q_u16(bx + 16), vy2 = vld1q_u16(by + 16);
    uint16x8_t vx3 = vld1q_u16(bx + 24), vy3 = vld1q_u16(by + 24);
    uint16x8_t vx4 = vld1q_u16(bx + 32), vy4 = vld1q_u16(by + 32);
    uint16x8_t vx5 = vld1q_u16(bx + 40), vy5 = vld1q_u16(by + 40);
    uint16x8_t vx6 = vld1q_u16(bx + 48), vy6 = vld1q_u16(by + 48);
    uint16x8_t vx7 = vld1q_u16(bx + 56), vy7 = vld1q_u16(by + 56);
    uint16x8_t vx8 = vld1q_u16(bx + 64), vy8 = vld1q_u16(by + 64);
    uint16x8_t vx9 = vld1q_u16(bx + 72), vy9 = vld1q_u16(by + 72);
    uint16x8_t vx10 = vld1q_u16(bx + 80), vy10 = vld1q_u16(by + 80);
    uint16x8_t vx11 = vld1q_u16(bx + 88), vy11 = vld1q_u16(by + 88);

    for (int r = r0; r < r1; r += 2) {
        uint8_t f0 = fl[r];
        uint16x8_t vk = vdupq_n_u16(kc[r].k);
        uint16x8_t vc = vdupq_n_u16(kc[r].c);
        uint16x8_t vis_q = vdupq_n_u16((f0 & RONDA_FLAG_LIN) ? 0u : 0xFFFFu);
        uint16x8_t vis_x = vdupq_n_u16((f0 & RONDA_FLAG_XOR) ? 0xFFFFu : 0u);
        PASO_POW2_NEON(vx0, vy0); PASO_POW2_NEON(vx1, vy1); PASO_POW2_NEON(vx2, vy2);
        PASO_POW2_NEON(vx3, vy3); PASO_POW2_NEON(vx4, vy4); PASO_POW2_NEON(vx5, vy5);
        PASO_POW2_NEON(vx6, vy6); PASO_POW2_NEON(vx7, vy7); PASO_POW2_NEON(vx8, vy8);
        PASO_POW2_NEON(vx9, vy9); PASO_POW2_NEON(vx10, vy10); PASO_POW2_NEON(vx11, vy11);

        uint8_t f1 = fl[r + 1];
        vk = vdupq_n_u16(kc[r + 1].k);
        vc = vdupq_n_u16(kc[r + 1].c);
        vis_q = vdupq_n_u16((f1 & RONDA_FLAG_LIN) ? 0u : 0xFFFFu);
        vis_x = vdupq_n_u16((f1 & RONDA_FLAG_XOR) ? 0xFFFFu : 0u);
        PASO_POW2_NEON(vy0, vx0); PASO_POW2_NEON(vy1, vx1); PASO_POW2_NEON(vy2, vx2);
        PASO_POW2_NEON(vy3, vx3); PASO_POW2_NEON(vy4, vx4); PASO_POW2_NEON(vy5, vx5);
        PASO_POW2_NEON(vy6, vx6); PASO_POW2_NEON(vy7, vx7); PASO_POW2_NEON(vy8, vx8);
        PASO_POW2_NEON(vy9, vx9); PASO_POW2_NEON(vy10, vx10); PASO_POW2_NEON(vy11, vx11);
    }

    vst1q_u16(bx + 0, vx0);   vst1q_u16(by + 0, vy0);
    vst1q_u16(bx + 8, vx1);   vst1q_u16(by + 8, vy1);
    vst1q_u16(bx + 16, vx2);  vst1q_u16(by + 16, vy2);
    vst1q_u16(bx + 24, vx3);  vst1q_u16(by + 24, vy3);
    vst1q_u16(bx + 32, vx4);  vst1q_u16(by + 32, vy4);
    vst1q_u16(bx + 40, vx5);  vst1q_u16(by + 40, vy5);
    vst1q_u16(bx + 48, vx6);  vst1q_u16(by + 48, vy6);
    vst1q_u16(bx + 56, vx7);  vst1q_u16(by + 56, vy7);
    vst1q_u16(bx + 64, vx8);  vst1q_u16(by + 64, vy8);
    vst1q_u16(bx + 72, vx9);  vst1q_u16(by + 72, vy9);
    vst1q_u16(bx + 80, vx10); vst1q_u16(by + 80, vy10);
    vst1q_u16(bx + 88, vx11); vst1q_u16(by + 88, vy11);
}
#undef PASO_POW2_NEON
#endif

// prof_final, si no es NULL, recibe la profundidad que queda en la pila.
static int ejecutar_nativa(JitFunc *f, const double *entrada, int nin, double *salida, int nout,
                           int64_t *prof_final) {
    double pila[JIT_PILA_MAX + JIT_CONTADORES];
    if (nin < 0 || nin > JIT_PILA_MAX || nout < 0) return -1;
    for (int i = 0; i < nin; i++) pila[i] = entrada ? entrada[i] : 0.0;
    if (f->rondas) {
        int64_t prof = f->fn_pre ? f->fn_pre(pila, nin) : nin;
        if (prof < 2 || prof > JIT_PILA_MAX) return -1;
        double ox, oy;
        rondas_eval_uno(f->rondas, pila[prof - 2], pila[prof - 1], &ox, &oy);
        pila[prof - 2] = ox;
        pila[prof - 1] = oy;
        if (f->fn_post) prof = f->fn_post(pila, prof);
        if (prof < 0 || prof > JIT_PILA_MAX || prof < nout) return -1;
        if (prof_final) *prof_final = prof;
        for (int i = 0; i < nout; i++) salida[i] = pila[prof - nout + i];
        return 0;
    }
    if (f->tiene_plan) {
        int64_t prof = f->fn_pre ? f->fn_pre(pila, nin) : nin;
        if (prof < 0 || prof > JIT_PILA_MAX) return -1;
        for (int t = 0; t < f->n_tramos_plan; t++) {
            prof = f->fn_plan[t] ? f->fn_plan[t](pila, prof)
                                 : ejecutar_simb_plan(f->planes[t], pila, prof, f->plan_reps[t]);
            if (prof < 0 || prof > JIT_PILA_MAX) return -1;
            if (f->fn_entre[t]) {
                prof = f->fn_entre[t](pila, prof);
                if (prof < 0 || prof > JIT_PILA_MAX) return -1;
            }
        }
        if (f->fn_post) prof = f->fn_post(pila, (int)prof);
        if (prof < 0 || prof > JIT_PILA_MAX) return -1;
        if (prof < nout) return -1;
        if (prof_final) *prof_final = prof;
        for (int i = 0; i < nout; i++) salida[i] = pila[prof - nout + i];
        return 0;
    }
    int64_t prof = f->fn(pila, nin);
    if (prof < 0 || prof > JIT_PILA_MAX) return -1;
    if (prof < nout) return -1;
    if (prof_final) *prof_final = prof;
    for (int i = 0; i < nout; i++) salida[i] = pila[prof - nout + i];
    return 0;
}

// Dos resultados son iguales si lo son sus bits (NaN incluido) o si difieren
// menos de una milésima de tolerancia relativa.
static int doble_igual(double a, double b) {
    if (a == b) return 1;
    if (a != a && b != b) return 1;
    double m = fmax(fabs(a), fabs(b));
    if (m < 1.0) m = 1.0;
    return fabs(a - b) <= 1e-12 * m;
}

static double valor_aleatorio(uint32_t *estado) {
    uint32_t x = *estado;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *estado = x;
    return ((double)(int32_t)x / 2147483648.0) * 3.0;
}

// Compara el intérprete con el código nativo con entradas fijas de enteros
// pequeños (los operandos de copy/index/roll, idiv, mod y bitshift son enteros)
// y aleatorias. Si no coinciden los resultados o la profundidad final, el
// código generado no es de fiar y no se devuelve.
static int verificar(JitFunc *f, const Bloque *raiz) {
    static const double enteras[][3] = {
        {0, 0, 0}, {1, 0, 0}, {2, 1, 0}, {1, 2, 3}, {-1, 3, 2}, {5, -2, 1},
    };
    const int fijas = (int)(sizeof enteras / sizeof enteras[0]);
    uint32_t estado = 0x9E3779B9u;
    for (int t = 0; t < fijas + 8; t++) {
        int nin = 1 + (t % 3);
        int nout = 1 + (t % 2);
        double entrada[4] = {0, 0, 0, 0}, sa[4] = {0, 0, 0, 0}, sb[4] = {0, 0, 0, 0};
        if (t < fijas) {
            memcpy(entrada, enteras[t], (size_t)nin * sizeof entrada[0]);
        } else {
            for (int i = 0; i < nin; i++) entrada[i] = valor_aleatorio(&estado);
        }
        int pa = 0;
        int64_t pb = 0;
        int ra = ejecutar_arbol(raiz, entrada, nin, sa, nout, &pa);
        int rb = ejecutar_nativa(f, entrada, nin, sb, nout, &pb);
        if (ra != rb) return 0;
        if (ra == 0) {
            if ((int64_t)pa != pb) return 0;  // misma profundidad final
            for (int i = 0; i < nout; i++)
                if (!doble_igual(sa[i], sb[i])) return 0;
        }
    }
    return 1;
}

// Comprobación conservadora de que el bloque siguiente descarta las ranuras
// zx y zy de un bucle cuadrático puro antes de leerlas o dejarlas en la pila.
typedef struct {
    uint8_t es_z;
    uint8_t es_const;
    int val;
} ElemZ;

typedef struct {
    ElemZ e[32];
    int d;
    int z_vivos;
} StkZ;

static int bloque_descarta_z_rec(const Bloque *b, StkZ *st, int nivel) {
    if (!b || nivel > 4) return 0;
    if (st->z_vivos == 0) return 1;
    for (int i = 0; i < b->n; i++) {
        const Item *it = &b->items[i];
        if (it->tipo == IT_NUM) {
            if (st->d >= 32) return 0;
            double d = it->num;
            int es_c = isfinite(d) && d >= -1000.0 && d <= 1000.0 && floor(d) == d;
            st->e[st->d++] = (ElemZ){0, (uint8_t)es_c, es_c ? (int)d : 0};
            continue;
        }
        if (it->tipo == IT_IFELSE) {
            if (st->d < 1 || st->e[--st->d].es_z) return 0;
            StkZ sa = *st, sb = *st;
            return bloque_descarta_z_rec(it->a, &sa, nivel + 1) &&
                   bloque_descarta_z_rec(it->b, &sb, nivel + 1);
        }
        if (it->tipo != IT_OP) return 0;
        switch (it->op) {
        case OP_POP:
            if (st->d < 1) return 0;
            if (st->e[--st->d].es_z) st->z_vivos--;
            if (st->z_vivos == 0) return 1;
            break;
        case OP_DUP:
            if (st->d < 1 || st->d >= 32) return 0;
            st->e[st->d] = st->e[st->d - 1];
            if (st->e[st->d].es_z) st->z_vivos++;
            st->d++;
            break;
        case OP_EXCH: {
            if (st->d < 2) return 0;
            ElemZ tmp = st->e[st->d - 1];
            st->e[st->d - 1] = st->e[st->d - 2];
            st->e[st->d - 2] = tmp;
            break;
        }
        case OP_COPY: {
            if (st->d < 1 || !st->e[st->d - 1].es_const) return 0;
            int m = st->e[--st->d].val;
            if (m < 0 || m > st->d || st->d + m > 32) return 0;
            for (int q = 0; q < m; q++) {
                ElemZ el = st->e[st->d - m + q];
                st->e[st->d + q] = el;
                if (el.es_z) st->z_vivos++;
            }
            st->d += m;
            break;
        }
        case OP_INDEX: {
            if (st->d < 1 || !st->e[st->d - 1].es_const) return 0;
            int m = st->e[--st->d].val;
            if (m < 0 || m >= st->d || st->d >= 32) return 0;
            ElemZ el = st->e[st->d - 1 - m];
            st->e[st->d++] = el;
            if (el.es_z) st->z_vivos++;
            break;
        }
        case OP_ROLL: {
            if (st->d < 2 || !st->e[st->d - 1].es_const || !st->e[st->d - 2].es_const)
                return 0;
            int j = st->e[--st->d].val;
            int n = st->e[--st->d].val;
            if (n < 0 || n > st->d) return 0;
            if (n > 1) {
                int sh = j % n;
                if (sh < 0) sh += n;
                if (sh > 0) {
                    ElemZ tmp[32];
                    int base = st->d - n;
                    for (int q = 0; q < n; q++) tmp[(q + sh) % n] = st->e[base + q];
                    for (int q = 0; q < n; q++) st->e[base + q] = tmp[q];
                }
            }
            break;
        }
        case OP_TRUE:
        case OP_FALSE:
            if (st->d >= 32) return 0;
            st->e[st->d++] = (ElemZ){0, 0, 0};
            break;
        case OP_NEG: case OP_ABS: case OP_CEILING: case OP_FLOOR: case OP_ROUND:
        case OP_TRUNCATE: case OP_SQRT: case OP_SIN: case OP_COS: case OP_EXP:
        case OP_LN: case OP_LOG: case OP_CVI: case OP_CVR: case OP_NOT:
            if (st->d < 1 || st->e[st->d - 1].es_z) return 0;
            st->e[st->d - 1] = (ElemZ){0, 0, 0};
            break;
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_IDIV:
        case OP_MOD: case OP_ATAN: case OP_AND: case OP_OR: case OP_XOR:
        case OP_BITSHIFT: case OP_EQ: case OP_NE: case OP_GT: case OP_GE:
        case OP_LT: case OP_LE:
            if (st->d < 2 || st->e[st->d - 1].es_z || st->e[st->d - 2].es_z) return 0;
            st->d--;
            st->e[st->d - 1] = (ElemZ){0, 0, 0};
            break;
        default:
            return 0;
        }
    }
    return st->z_vivos == 0;
}

static int bloque_descarta_z(const Bloque *b, const SimbQuadPuro *q, int n_slots) {
    if (!b || !q || n_slots != 5) return 0;
    StkZ st;
    memset(&st, 0, sizeof st);
    st.d = n_slots;
    for (int s = 0; s < n_slots; s++) {
        if (s == q->s_zx || s == q->s_zy) {
            st.e[s].es_z = 1;
            st.z_vivos++;
        }
    }
    if (st.z_vivos != 2) return 0;
    return bloque_descarta_z_rec(b, &st, 0);
}

#endif  // JIT_NATIVO

JitFunc *jit_compilar(const uint8_t *codigo, size_t n) {
    Bloque *raiz = analizar(codigo, n);
    if (!raiz) return NULL;
#ifndef JIT_NATIVO
    bloque_libre(raiz);
    return NULL;
#else
    // Camino rápido para redes de rondas modulares con clave variable por ronda.
    {
        int pre_fin = 0, post_ini = 0;
        JitRondas *jr = NULL;
        if (detectar_rondas_mod(raiz, &pre_fin, &post_ini, &jr)) {
            Bloque *pre = bloque_nuevo();
            Bloque *post = bloque_nuevo();
            int ok = pre != NULL && post != NULL;
            for (int i = 0; ok && i < pre_fin; i++)
                if (bloque_anade_simple(pre, raiz->items[i])) ok = 0;
            for (int i = post_ini; ok && i < raiz->n; i++)
                if (bloque_anade_simple(post, raiz->items[i])) ok = 0;
            Sombra sp_pre = {0}, sp_post = {0};
            sp_pre.d = 2; sp_pre.maximo = 2; sp_pre.minimo = 2;
            sp_post.d = 2; sp_post.maximo = 2; sp_post.minimo = 2;
            ok = ok && (pre->n == 0 || sombra_bloque(pre, &sp_pre)) &&
                 (post->n == 0 || sombra_bloque(post, &sp_post));
            if (ok) {
                JitFunc *fp_pre = pre->n > 0 ? generar_nativo(pre, sp_pre.maximo) : NULL;
                int max_post = sp_post.maximo - 2;
                if (max_post < 0) max_post = 0;
                JitFunc *fp_post = post->n > 0 ? generar_nativo(post, max_post) : NULL;
                if ((pre->n == 0 || fp_pre) && (post->n == 0 || fp_post)) {
                    JitFunc *fp = a_calloc(1, sizeof *fp);
                    if (fp) {
                        fp->rondas = jr;
                        jr = NULL;
                        fp->bucles = 1;
                        if (fp_pre) {
                            fp->fn_pre = fp_pre->fn;
                            fp->mem_pre = fp_pre->memoria;
                            fp->tam_pre = fp_pre->tam;
                            free(fp_pre);
                        }
                        if (fp_post) {
                            fp->fn_post = fp_post->fn;
                            fp->mem_post = fp_post->memoria;
                            fp->tam_post = fp_post->tam;
                            free(fp_post);
                        }
                        bloque_libre_superficial(pre);
                        bloque_libre_superficial(post);
                        // Verificación rápida con las entradas válidas de dominio [0..P-1].
                        int ver_ok = 1;
                        static const double vp[][2] = {{0, 0}, {1, 2}, {17, 42}, {500, 777}};
                        for (int tv = 0; tv < 4 && ver_ok; tv++) {
                            double sa[4] = {0}, sb[4] = {0};
                            int pa = 0;
                            int64_t pb = 0;
                            int ra = ejecutar_arbol(raiz, vp[tv], 2, sa, 3, &pa);
                            int rb = ejecutar_nativa(fp, vp[tv], 2, sb, 3, &pb);
                            if (ra != rb || (ra == 0 && (int64_t)pa != pb)) ver_ok = 0;
                            for (int c = 0; c < 3 && ver_ok && ra == 0; c++)
                                if (!doble_igual(sa[c], sb[c])) ver_ok = 0;
                        }
                        if (ver_ok) {
                            bloque_libre(raiz);
                            return fp;
                        }
                        jit_libre(fp);
                        goto despues_rondas;
                    }
                }
                jit_libre(fp_pre);
                jit_libre(fp_post);
            }
            bloque_libre_superficial(pre);
            bloque_libre_superficial(post);
            if (jr) rondas_libre(jr);
        }
    }
despues_rondas:
    detectar_bucles(raiz);
    // Camino rápido portátil: 1..JIT_PLAN_TRAMOS_MAX bucles simbólicos de nivel
    // superior con detección de ciclos de Brent exacta (cierra órbitas periódicas
    // y bucles multifase en decenas de iteraciones en lugar de miles).
    {
        int idxs[JIT_PLAN_TRAMOS_MAX], n_bucles = 0;
        for (int i = 0; i < raiz->n; i++) {
            if (raiz->items[i].tipo == IT_BUCLE) {
                if (n_bucles < JIT_PLAN_TRAMOS_MAX) idxs[n_bucles] = i;
                n_bucles++;
            }
        }
        if (n_bucles >= 1 && n_bucles <= JIT_PLAN_TRAMOS_MAX) {
            SimbPlan *planes[JIT_PLAN_TRAMOS_MAX] = {0};
            int ok_planes = 1;
            for (int k = 0; k < n_bucles; k++) {
                planes[k] = a_malloc(sizeof *planes[k]);
                int ok_k = planes[k] && construir_simb_plan(raiz->items[idxs[k]].a, planes[k]);
                if (!ok_k) {
                    ok_planes = 0;
                    break;
                }
            }
            if (ok_planes) {
                Bloque *pre = bloque_nuevo();
                Bloque *post = bloque_nuevo();
                Bloque *entre[JIT_PLAN_TRAMOS_MAX] = {0};
                int ok_split = pre != NULL && post != NULL;
                for (int i = 0; ok_split && i < idxs[0]; i++)
                    if (bloque_anade_simple(pre, raiz->items[i])) ok_split = 0;
                for (int k = 0; ok_split && k + 1 < n_bucles; k++) {
                    entre[k] = bloque_nuevo();
                    if (!entre[k]) { ok_split = 0; break; }
                    for (int i = idxs[k] + 1; ok_split && i < idxs[k + 1]; i++)
                        if (bloque_anade_simple(entre[k], raiz->items[i])) ok_split = 0;
                }
                for (int i = idxs[n_bucles - 1] + 1; ok_split && i < raiz->n; i++)
                    if (bloque_anade_simple(post, raiz->items[i])) ok_split = 0;

                Sombra sp_pre = {0}, sp_post = {0}, sp_entre[JIT_PLAN_TRAMOS_MAX];
                memset(sp_entre, 0, sizeof sp_entre);
                int ok_sombra = ok_split && sombra_bloque(pre, &sp_pre);
                int cur_d = sp_pre.d;
                int d_entre0[JIT_PLAN_TRAMOS_MAX] = {0};
                for (int k = 0; ok_sombra && k + 1 < n_bucles; k++) {
                    if (cur_d < planes[k]->n_slots) cur_d = planes[k]->n_slots;
                    d_entre0[k] = cur_d;
                    sp_entre[k].d = cur_d;
                    sp_entre[k].maximo = cur_d;
                    sp_entre[k].minimo = cur_d;
                    ok_sombra = sombra_bloque(entre[k], &sp_entre[k]);
                    cur_d = sp_entre[k].d;
                }
                // post consume valores dejados por pre+bucles: arranca con profundidad >= max n_slots.
                int d_post0 = cur_d + planes[n_bucles - 1]->n_slots;
                if (d_post0 < planes[n_bucles - 1]->n_slots)
                    d_post0 = planes[n_bucles - 1]->n_slots;
                sp_post.d = d_post0;
                sp_post.maximo = d_post0;
                sp_post.minimo = d_post0;
                ok_sombra = ok_sombra && sombra_bloque(post, &sp_post);
                int max_post = sp_post.maximo - d_post0;
                if (max_post < 0) max_post = 0;
                if (ok_sombra) {
                    JitFunc *fp_pre = pre->n > 0 ? generar_nativo(pre, sp_pre.maximo) : NULL;
                    JitFunc *fp_post = post->n > 0 ? generar_nativo(post, max_post) : NULL;
                    JitFunc *fp_entre[JIT_PLAN_TRAMOS_MAX] = {0};
                    int ok_gen = (pre->n == 0 || fp_pre) && (post->n == 0 || fp_post);
                    for (int k = 0; ok_gen && k + 1 < n_bucles; k++) {
                        if (entre[k]->n > 0) {
                            int me = sp_entre[k].maximo - d_entre0[k];
                            if (me < 0) me = 0;
                            fp_entre[k] = generar_nativo(entre[k], me);
                            if (!fp_entre[k]) ok_gen = 0;
                        }
                    }
                    if (ok_gen) {
                        JitFunc *fp = a_calloc(1, sizeof *fp);
                        if (fp) {
                            fp->tiene_plan = 1;
                            fp->bucles = n_bucles;
                            fp->n_tramos_plan = n_bucles;
                            if (fp_pre) {
                                fp->fn_pre = fp_pre->fn;
                                fp->mem_pre = fp_pre->memoria;
                                fp->tam_pre = fp_pre->tam;
                                free(fp_pre);
                            }
                            if (fp_post) {
                                fp->fn_post = fp_post->fn;
                                fp->mem_post = fp_post->memoria;
                                fp->tam_post = fp_post->tam;
                                free(fp_post);
                            }
                            for (int k = 0; k < n_bucles; k++) {
                                fp->planes[k] = planes[k];
                                planes[k] = NULL;
                                fp->plan_reps[k] = raiz->items[idxs[k]].repeticiones;
                                if (fp->planes[k]->quad_puro.activo) {
                                    const Bloque *sig = (k + 1 < n_bucles) ? entre[k] : post;
                                    fp->planes[k]->quad_puro.z_muerto =
                                        (uint8_t)bloque_descarta_z(sig, &fp->planes[k]->quad_puro,
                                                                   fp->planes[k]->n_slots);
                                }
                                // Bucle cuadrático puro: lo ejecuta el camino
                                // rápido de ejecutar_simb_plan (punto fijo y
                                // Brent), no el plan nativo escalar.
                                JitFunc *fp_plan = fp->planes[k]->quad_puro.activo
                                                       ? NULL
                                                       : generar_simb_plan_nativo(fp->planes[k], fp->plan_reps[k]);
                                if (fp_plan) {
                                    fp->fn_plan[k] = fp_plan->fn;
                                    fp->mem_plan[k] = fp_plan->memoria;
                                    fp->tam_plan[k] = fp_plan->tam;
                                    free(fp_plan);
                                }
                                if (fp_entre[k]) {
                                    fp->fn_entre[k] = fp_entre[k]->fn;
                                    fp->mem_entre[k] = fp_entre[k]->memoria;
                                    fp->tam_entre[k] = fp_entre[k]->tam;
                                    free(fp_entre[k]);
                                }
                            }
                            int ver_ok = verificar(fp, raiz);
                            if (ver_ok) {
                                bloque_libre_superficial(pre);
                                bloque_libre_superficial(post);
                                for (int k = 0; k + 1 < n_bucles; k++) bloque_libre_superficial(entre[k]);
                                bloque_libre(raiz);
                                return fp;
                            }
                            jit_libre(fp);
                        }
                    } else {
                        jit_libre(fp_pre);
                        jit_libre(fp_post);
                        for (int k = 0; k + 1 < n_bucles; k++) jit_libre(fp_entre[k]);
                    }
                }
                bloque_libre_superficial(pre);
                bloque_libre_superficial(post);
                for (int k = 0; k + 1 < n_bucles; k++) bloque_libre_superficial(entre[k]);
            }
            for (int k = 0; k < n_bucles; k++) free(planes[k]);
        }
    }
    Sombra s;
    memset(&s, 0, sizeof s);
    if (!sombra_bloque(raiz, &s)) {
        bloque_libre(raiz);
        return NULL;
    }
    JitFunc *f = generar_nativo(raiz, s.maximo);
    if (!f) {
        bloque_libre(raiz);
        return NULL;
    }
    int bien = verificar(f, raiz);
    bloque_libre(raiz);
    if (!bien) {
        jit_libre(f);
        return NULL;
    }
    return f;
#endif
}

#ifdef JIT_NATIVO
// 1 si algún tramo del plan se beneficia del camino por lotes: el bucle
// cuadrático-trigonométrico reconocido o una función de alta frecuencia (seno o
// coseno junto a una constante grande, que evita la rejilla adaptativa).
static int jit_plan_es_lote(const JitFunc *f) {
    if (!f->tiene_plan) return 0;
    for (int t = 0; t < f->n_tramos_plan; t++) {
        const SimbPlan *pl = f->planes[t];
        if (!pl) continue;
        if (pl->quad.activo || pl->quad_puro.activo) return 1;
        int hay_trig = 0, hay_const_grande = 0;
        for (int i = 0; i < pl->n_ins; i++) {
            const SimbIns *in = &pl->ins[i];
            if (in->op == OP_SIN || in->op == OP_COS) hay_trig = 1;
            else if (in->op == SIMB_INS_CONST && fabs(in->val) > 10.0) hay_const_grande = 1;
        }
        if (hay_trig && hay_const_grande) return 1;
    }
    return 0;
}
#endif

int jit_eval(JitFunc *f, const double *entrada, int nin, double *salida, int nout) {
#ifdef JIT_NATIVO
    if (!f || (!f->fn && !f->tiene_plan && !f->rondas)) return -1;
    if (nin > 0 && !entrada) return -1;
    if (nout > 0 && !salida) return -1;
    return ejecutar_nativa(f, entrada, nin, salida, nout, NULL);
#else
    (void)f;
    (void)entrada;
    (void)nin;
    (void)salida;
    (void)nout;
    return -1;
#endif
}

int jit_tiene_lote(const JitFunc *f) {
#ifdef JIT_NATIVO
    return f && (f->rondas != NULL || jit_plan_es_lote(f));
#else
    (void)f;
    return 0;
#endif
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
// Lote de 4 píxeles para el plan prefijo + bucle cuadrático-trigonométrico +
// sufijo: el tramo 0 va escalar (como siempre) y el 1 lo acelera
// quad_eval_4_avx2; lo que no termine el núcleo vectorial lo termina
// ejecutar_simb_plan, exacto. Devuelve los píxeles procesados (múltiplo de 4)
// o -1 si algo falla.
static int lote_quad_4(JitFunc *f, double max_frac, const double *entrada,
                       double *salida, int nout, int n) {
    const SimbPlan *pl1 = f->planes[1];
    const SimbQuadTrig *q = &pl1->quad;
    const int ns1 = pl1->n_slots;
    int inicio = 0;
    for (; inicio + 4 <= n; inicio += 4) {
        double pila4[4][JIT_PILA_MAX + JIT_CONTADORES];
        int64_t prof4[4];
        double cxv[4], cyv[4], zxv[4], zyv[4], nv[4];
        for (int k = 0; k < 4; k++) {
            double *pi = pila4[k];
            pi[0] = entrada[(inicio + k) * 2];
            pi[1] = entrada[(inicio + k) * 2 + 1];
            prof4[k] = f->fn_pre ? f->fn_pre(pi, 2) : 2;
            if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX) return -1;
        }
        // Tramo 0: si es un bucle cuadrático puro, cuatro carriles en lockstep
        // con el núcleo vectorial y el escalar remata lo que falte a cada uno.
        if (!f->fn_plan[0] && f->planes[0]->quad_puro.activo) {
            const SimbPlan *pl0 = f->planes[0];
            const SimbQuadPuro *q0 = &pl0->quad_puro;
            const int ns0 = pl0->n_slots;
            double cx0[4], cy0[4], zx0[4], zy0[4], n0[4];
            for (int k = 0; k < 4; k++) {
                double *pi = pila4[k];
                if (prof4[k] < ns0) return -1;
                const double *base0 = pi + prof4[k] - ns0;
                cx0[k] = base0[q0->s_cx];
                cy0[k] = base0[q0->s_cy];
                zx0[k] = base0[q0->s_zx];
                zy0[k] = base0[q0->s_zy];
                n0[k] = base0[q0->s_n];
            }
            const int hechas0 = quad_puro_eval_4_avx2(q0, f->plan_reps[0],
                                                     cx0, cy0, zx0, zy0, n0);
            for (int k = 0; k < 4; k++) {
                double *pi = pila4[k];
                double *base0 = pi + prof4[k] - ns0;
                base0[q0->s_cx] = cx0[k];
                base0[q0->s_cy] = cy0[k];
                base0[q0->s_zx] = zx0[k];
                base0[q0->s_zy] = zy0[k];
                base0[q0->s_n] = n0[k];
                if (hechas0 < f->plan_reps[0]) {
                    prof4[k] = ejecutar_simb_plan(pl0, pi, prof4[k],
                                                 f->plan_reps[0] - hechas0);
                    if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX) return -1;
                }
            }
        } else {
            for (int k = 0; k < 4; k++) {
                double *pi = pila4[k];
                prof4[k] = f->fn_plan[0]
                               ? f->fn_plan[0](pi, prof4[k])
                               : ejecutar_simb_plan(f->planes[0], pi, prof4[k], f->plan_reps[0]);
                if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX) return -1;
            }
        }
        for (int k = 0; k < 4; k++) {
            double *pi = pila4[k];
            if (f->fn_entre[0]) {
                prof4[k] = f->fn_entre[0](pi, prof4[k]);
                if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX) return -1;
            }
            if (prof4[k] < ns1) return -1;
            const double *base = pi + prof4[k] - ns1;
            cxv[k] = base[q->s_cx];
            cyv[k] = base[q->s_cy];
            zxv[k] = base[q->s_zx];
            zyv[k] = base[q->s_zy];
            nv[k] = base[q->s_n];
        }
        const int hechas = quad_eval_4_avx2(q, max_frac, f->plan_reps[1],
                                           cxv, cyv, zxv, zyv, nv);
        for (int k = 0; k < 4; k++) {
            double *pi = pila4[k];
            int64_t prof = prof4[k];
            double *base = pi + prof - ns1;
            base[q->s_cx] = cxv[k];
            base[q->s_cy] = cyv[k];
            base[q->s_zx] = zxv[k];
            base[q->s_zy] = zyv[k];
            base[q->s_n] = nv[k];
            if (hechas < f->plan_reps[1]) {
                prof = ejecutar_simb_plan(pl1, pi, prof, f->plan_reps[1] - hechas);
                if (prof < 0 || prof > JIT_PILA_MAX) return -1;
            }
            if (f->fn_entre[1]) {
                prof = f->fn_entre[1](pi, prof);
                if (prof < 0 || prof > JIT_PILA_MAX) return -1;
            }
            if (f->fn_post) prof = f->fn_post(pi, prof);
            if (prof < 0 || prof > JIT_PILA_MAX || prof < nout) return -1;
            for (int c = 0; c < nout; c++)
                salida[(inicio + k) * nout + c] = pi[prof - nout + c];
        }
    }
    return inicio;
}
// Lote de 4 píxeles para un único tramo cuadrático puro (oráculo y sus variantes).
static int lote_quad_puro_4(JitFunc *f, const double *entrada,
                            double *salida, int nout, int n) {
    const SimbPlan *pl0 = f->planes[0];
    const SimbQuadPuro *q0 = &pl0->quad_puro;
    const int ns0 = pl0->n_slots;
    const int check_card = q0->z_muerto && q0->k_xy == 2.0 && !q0->abs_tx &&
                           !q0->abs_ty && !q0->abs_zy && q0->r2 == 4.0 &&
                           q0->delta_n == 1.0 && f->plan_reps[0] > 0;
    int inicio = 0;
    for (; inicio + 4 <= n; inicio += 4) {
        double pila4[4][JIT_PILA_MAX + JIT_CONTADORES];
        int64_t prof4[4];
        double cx0[4], cy0[4], zx0[4], zy0[4], n0[4];
        int hay_card = 0;
        for (int k = 0; k < 4; k++) {
            double *pi = pila4[k];
            pi[0] = entrada[(inicio + k) * 2];
            pi[1] = entrada[(inicio + k) * 2 + 1];
            prof4[k] = f->fn_pre ? f->fn_pre(pi, 2) : 2;
            if (prof4[k] < ns0 || prof4[k] > JIT_PILA_MAX) return -1;
            const double *base0 = pi + prof4[k] - ns0;
            cx0[k] = base0[q0->s_cx];
            cy0[k] = base0[q0->s_cy];
            zx0[k] = base0[q0->s_zx];
            zy0[k] = base0[q0->s_zy];
            n0[k] = base0[q0->s_n];
            if (check_card && zx0[k] == 0.0 && zy0[k] == 0.0 && n0[k] == 0.0) {
                const double xm = cx0[k] - 0.25;
                const double cy2 = cy0[k] * cy0[k];
                const double qc = xm * xm + cy2;
                const double rhs_c = 0.25 * cy2;
                const double xp = cx0[k] + 1.0;
                if (qc * (qc + xm) < rhs_c - 1e-12 * (1.0 + rhs_c) ||
                    xp * xp + cy2 < 0.0625 - 1e-12)
                    hay_card = 1;
            }
        }
        int hechas0 = 0;
        if (!hay_card)
            hechas0 = quad_puro_eval_4_avx2(q0, f->plan_reps[0], cx0, cy0, zx0, zy0, n0);
        for (int k = 0; k < 4; k++) {
            double *pi = pila4[k];
            double *base0 = pi + prof4[k] - ns0;
            if (!hay_card) {
                base0[q0->s_cx] = cx0[k];
                base0[q0->s_cy] = cy0[k];
                base0[q0->s_zx] = zx0[k];
                base0[q0->s_zy] = zy0[k];
                base0[q0->s_n] = n0[k];
            }
            if (hechas0 < f->plan_reps[0]) {
                prof4[k] = ejecutar_simb_plan(pl0, pi, prof4[k], f->plan_reps[0] - hechas0);
                if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX) return -1;
            }
            if (f->fn_post) prof4[k] = f->fn_post(pi, prof4[k]);
            if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX || prof4[k] < nout) return -1;
            for (int c = 0; c < nout; c++)
                salida[(inicio + k) * nout + c] = pi[prof4[k] - nout + c];
        }
    }
    return inicio;
}
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
// Versión NEON 4-wide (doble vector float64x2_t) para un único tramo cuadrático puro.
static int lote_quad_puro_4_neon(JitFunc *f, const double *entrada,
                                 double *salida, int nout, int n) {
    const SimbPlan *pl0 = f->planes[0];
    const SimbQuadPuro *q0 = &pl0->quad_puro;
    const int ns0 = pl0->n_slots;
    const int check_card = q0->z_muerto && q0->k_xy == 2.0 && !q0->abs_tx &&
                           !q0->abs_ty && !q0->abs_zy && q0->r2 == 4.0 &&
                           q0->delta_n == 1.0 && f->plan_reps[0] > 0;
    int inicio = 0;
    for (; inicio + 4 <= n; inicio += 4) {
        double pila4[4][JIT_PILA_MAX + JIT_CONTADORES];
        int64_t prof4[4];
        double cx0[4], cy0[4], zx0[4], zy0[4], n0[4];
        int hay_card = 0;
        for (int k = 0; k < 4; k++) {
            double *pi = pila4[k];
            pi[0] = entrada[(inicio + k) * 2];
            pi[1] = entrada[(inicio + k) * 2 + 1];
            prof4[k] = f->fn_pre ? f->fn_pre(pi, 2) : 2;
            if (prof4[k] < ns0 || prof4[k] > JIT_PILA_MAX) return -1;
            const double *base0 = pi + prof4[k] - ns0;
            cx0[k] = base0[q0->s_cx];
            cy0[k] = base0[q0->s_cy];
            zx0[k] = base0[q0->s_zx];
            zy0[k] = base0[q0->s_zy];
            n0[k] = base0[q0->s_n];
            if (check_card && zx0[k] == 0.0 && zy0[k] == 0.0 && n0[k] == 0.0) {
                const double xm = cx0[k] - 0.25;
                const double cy2 = cy0[k] * cy0[k];
                const double qc = xm * xm + cy2;
                const double rhs_c = 0.25 * cy2;
                const double xp = cx0[k] + 1.0;
                if (qc * (qc + xm) < rhs_c - 1e-12 * (1.0 + rhs_c) ||
                    xp * xp + cy2 < 0.0625 - 1e-12)
                    hay_card = 1;
            }
        }
        int hechas0 = 0;
        if (!hay_card)
            hechas0 = quad_puro_eval_4_neon(q0, f->plan_reps[0], cx0, cy0, zx0, zy0, n0);
        for (int k = 0; k < 4; k++) {
            double *pi = pila4[k];
            double *base0 = pi + prof4[k] - ns0;
            if (!hay_card) {
                base0[q0->s_cx] = cx0[k];
                base0[q0->s_cy] = cy0[k];
                base0[q0->s_zx] = zx0[k];
                base0[q0->s_zy] = zy0[k];
                base0[q0->s_n] = n0[k];
            }
            if (hechas0 < f->plan_reps[0]) {
                prof4[k] = ejecutar_simb_plan(pl0, pi, prof4[k], f->plan_reps[0] - hechas0);
                if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX) return -1;
            }
            if (f->fn_post) prof4[k] = f->fn_post(pi, prof4[k]);
            if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX || prof4[k] < nout) return -1;
            for (int c = 0; c < nout; c++)
                salida[(inicio + k) * nout + c] = pi[prof4[k] - nout + c];
        }
    }
    return inicio;
}

// Versión NEON 4-wide (doble vector float64x2_t) de lote_quad_4.
static int lote_quad_4_neon(JitFunc *f, double max_frac, const double *entrada,
                            double *salida, int nout, int n) {
    const SimbPlan *pl1 = f->planes[1];
    const SimbQuadTrig *q = &pl1->quad;
    const int ns1 = pl1->n_slots;
    int inicio = 0;
    for (; inicio + 4 <= n; inicio += 4) {
        double pila4[4][JIT_PILA_MAX + JIT_CONTADORES];
        int64_t prof4[4];
        double cxv[4], cyv[4], zxv[4], zyv[4], nv[4];
        for (int k = 0; k < 4; k++) {
            double *pi = pila4[k];
            pi[0] = entrada[(inicio + k) * 2];
            pi[1] = entrada[(inicio + k) * 2 + 1];
            prof4[k] = f->fn_pre ? f->fn_pre(pi, 2) : 2;
            if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX) return -1;
        }
        if (!f->fn_plan[0] && f->planes[0]->quad_puro.activo) {
            const SimbPlan *pl0 = f->planes[0];
            const SimbQuadPuro *q0 = &pl0->quad_puro;
            const int ns0 = pl0->n_slots;
            double cx0[4], cy0[4], zx0[4], zy0[4], n0[4];
            for (int k = 0; k < 4; k++) {
                double *pi = pila4[k];
                if (prof4[k] < ns0) return -1;
                const double *base0 = pi + prof4[k] - ns0;
                cx0[k] = base0[q0->s_cx];
                cy0[k] = base0[q0->s_cy];
                zx0[k] = base0[q0->s_zx];
                zy0[k] = base0[q0->s_zy];
                n0[k] = base0[q0->s_n];
            }
            const int hechas0 = quad_puro_eval_4_neon(q0, f->plan_reps[0],
                                                      cx0, cy0, zx0, zy0, n0);
            for (int k = 0; k < 4; k++) {
                double *pi = pila4[k];
                double *base0 = pi + prof4[k] - ns0;
                base0[q0->s_cx] = cx0[k];
                base0[q0->s_cy] = cy0[k];
                base0[q0->s_zx] = zx0[k];
                base0[q0->s_zy] = zy0[k];
                base0[q0->s_n] = n0[k];
                if (hechas0 < f->plan_reps[0]) {
                    prof4[k] = ejecutar_simb_plan(pl0, pi, prof4[k],
                                                  f->plan_reps[0] - hechas0);
                    if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX) return -1;
                }
            }
        } else {
            for (int k = 0; k < 4; k++) {
                double *pi = pila4[k];
                prof4[k] = f->fn_plan[0]
                               ? f->fn_plan[0](pi, prof4[k])
                               : ejecutar_simb_plan(f->planes[0], pi, prof4[k], f->plan_reps[0]);
                if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX) return -1;
            }
        }
        for (int k = 0; k < 4; k++) {
            double *pi = pila4[k];
            if (f->fn_entre[0]) {
                prof4[k] = f->fn_entre[0](pi, prof4[k]);
                if (prof4[k] < 0 || prof4[k] > JIT_PILA_MAX) return -1;
            }
            if (prof4[k] < ns1) return -1;
            const double *base = pi + prof4[k] - ns1;
            cxv[k] = base[q->s_cx];
            cyv[k] = base[q->s_cy];
            zxv[k] = base[q->s_zx];
            zyv[k] = base[q->s_zy];
            nv[k] = base[q->s_n];
        }
        const int hechas = quad_eval_4_neon(q, max_frac, f->plan_reps[1],
                                            cxv, cyv, zxv, zyv, nv);
        for (int k = 0; k < 4; k++) {
            double *pi = pila4[k];
            int64_t prof = prof4[k];
            double *base = pi + prof - ns1;
            base[q->s_cx] = cxv[k];
            base[q->s_cy] = cyv[k];
            base[q->s_zx] = zxv[k];
            base[q->s_zy] = zyv[k];
            base[q->s_n] = nv[k];
            if (hechas < f->plan_reps[1]) {
                prof = ejecutar_simb_plan(pl1, pi, prof, f->plan_reps[1] - hechas);
                if (prof < 0 || prof > JIT_PILA_MAX) return -1;
            }
            if (f->fn_entre[1]) {
                prof = f->fn_entre[1](pi, prof);
                if (prof < 0 || prof > JIT_PILA_MAX) return -1;
            }
            if (f->fn_post) prof = f->fn_post(pi, prof);
            if (prof < 0 || prof > JIT_PILA_MAX || prof < nout) return -1;
            for (int c = 0; c < nout; c++)
                salida[(inicio + k) * nout + c] = pi[prof - nout + c];
        }
    }
    return inicio;
}

// Versión NEON 2-wide de lote_quad_4 (cola de 2 píxeles).
static int lote_quad_2(JitFunc *f, double max_frac, const double *entrada,
                       double *salida, int nout, int n) {
    const SimbPlan *pl1 = f->planes[1];
    const SimbQuadTrig *q = &pl1->quad;
    const int ns1 = pl1->n_slots;
    int inicio = 0;
    for (; inicio + 2 <= n; inicio += 2) {
        double pila2[2][JIT_PILA_MAX + JIT_CONTADORES];
        int64_t prof2[2];
        double cxv[2], cyv[2], zxv[2], zyv[2], nv[2];
        for (int k = 0; k < 2; k++) {
            double *pi = pila2[k];
            pi[0] = entrada[(inicio + k) * 2];
            pi[1] = entrada[(inicio + k) * 2 + 1];
            prof2[k] = f->fn_pre ? f->fn_pre(pi, 2) : 2;
            if (prof2[k] < 0 || prof2[k] > JIT_PILA_MAX) return -1;
        }
        if (!f->fn_plan[0] && f->planes[0]->quad_puro.activo) {
            const SimbPlan *pl0 = f->planes[0];
            const SimbQuadPuro *q0 = &pl0->quad_puro;
            const int ns0 = pl0->n_slots;
            double cx0[2], cy0[2], zx0[2], zy0[2], n0[2];
            for (int k = 0; k < 2; k++) {
                double *pi = pila2[k];
                if (prof2[k] < ns0) return -1;
                const double *base0 = pi + prof2[k] - ns0;
                cx0[k] = base0[q0->s_cx];
                cy0[k] = base0[q0->s_cy];
                zx0[k] = base0[q0->s_zx];
                zy0[k] = base0[q0->s_zy];
                n0[k] = base0[q0->s_n];
            }
            const int hechas0 = quad_puro_eval_2_neon(q0, f->plan_reps[0],
                                                     cx0, cy0, zx0, zy0, n0);
            for (int k = 0; k < 2; k++) {
                double *pi = pila2[k];
                double *base0 = pi + prof2[k] - ns0;
                base0[q0->s_cx] = cx0[k];
                base0[q0->s_cy] = cy0[k];
                base0[q0->s_zx] = zx0[k];
                base0[q0->s_zy] = zy0[k];
                base0[q0->s_n] = n0[k];
                if (hechas0 < f->plan_reps[0]) {
                    prof2[k] = ejecutar_simb_plan(pl0, pi, prof2[k],
                                                 f->plan_reps[0] - hechas0);
                    if (prof2[k] < 0 || prof2[k] > JIT_PILA_MAX) return -1;
                }
            }
        } else {
            for (int k = 0; k < 2; k++) {
                double *pi = pila2[k];
                prof2[k] = f->fn_plan[0]
                               ? f->fn_plan[0](pi, prof2[k])
                               : ejecutar_simb_plan(f->planes[0], pi, prof2[k], f->plan_reps[0]);
                if (prof2[k] < 0 || prof2[k] > JIT_PILA_MAX) return -1;
            }
        }
        for (int k = 0; k < 2; k++) {
            double *pi = pila2[k];
            if (f->fn_entre[0]) {
                prof2[k] = f->fn_entre[0](pi, prof2[k]);
                if (prof2[k] < 0 || prof2[k] > JIT_PILA_MAX) return -1;
            }
            if (prof2[k] < ns1) return -1;
            const double *base = pi + prof2[k] - ns1;
            cxv[k] = base[q->s_cx];
            cyv[k] = base[q->s_cy];
            zxv[k] = base[q->s_zx];
            zyv[k] = base[q->s_zy];
            nv[k] = base[q->s_n];
        }
        const int hechas = quad_eval_2_neon(q, max_frac, f->plan_reps[1],
                                           cxv, cyv, zxv, zyv, nv);
        for (int k = 0; k < 2; k++) {
            double *pi = pila2[k];
            int64_t prof = prof2[k];
            double *base = pi + prof - ns1;
            base[q->s_cx] = cxv[k];
            base[q->s_cy] = cyv[k];
            base[q->s_zx] = zxv[k];
            base[q->s_zy] = zyv[k];
            base[q->s_n] = nv[k];
            if (hechas < f->plan_reps[1]) {
                prof = ejecutar_simb_plan(pl1, pi, prof, f->plan_reps[1] - hechas);
                if (prof < 0 || prof > JIT_PILA_MAX) return -1;
            }
            if (f->fn_entre[1]) {
                prof = f->fn_entre[1](pi, prof);
                if (prof < 0 || prof > JIT_PILA_MAX) return -1;
            }
            if (f->fn_post) prof = f->fn_post(pi, prof);
            if (prof < 0 || prof > JIT_PILA_MAX || prof < nout) return -1;
            for (int c = 0; c < nout; c++)
                salida[(inicio + k) * nout + c] = pi[prof - nout + c];
        }
    }
    return inicio;
}
#endif

#if defined(__ARM_NEON) && defined(__aarch64__)
// Ruta rápida del lote con PM16 en NEON + co-ejecución escalar (72 px/bloque
// cuando existen tablas sq/red en L1D; 64 px/bloque en NEON puro si no).
// Procesa superlotes de hasta 1008 píxeles dividiendo las rondas en franjas de
// 2048 para mantener ks[] caliente en L1D.
static int rondas_lote_pm16_neon(JitFunc *f, const double *entrada, double *salida,
                                 int nout, int n) {
    JitRondas *jr = f->rondas;
    const uint32_t P = jr->modulo;
    const int R = jr->n_rondas;
    const int R_par = R & ~1;
    const int sin_pre = !f->fn_pre || jr->pre_es_cvi_id;
    const int usa_mixto = jr->pm16_sq && jr->pm16_red;
    enum { LOTE_MAX = 1000, BUF_CAP = 1088, TILE_R = 2048 };
    int base = 0;
    while (base < n) {
        int m = n - base;
        if (m > LOTE_MAX) m = LOTE_MAX;
        _Alignas(16) uint16_t bx[BUF_CAP], by[BUF_CAP];
        int ok = 1;
        for (int k = 0; k < m; k++) {
            double dx = entrada[(base + k) * 2 + 0];
            double dy = entrada[(base + k) * 2 + 1];
            if (sin_pre) {
                if (jr->hay_pre_cvi) { dx = trunc(dx); dy = trunc(dy); }
            } else {
                double pila[JIT_PILA_MAX + JIT_CONTADORES];
                pila[0] = dx;
                pila[1] = dy;
                int64_t pr = f->fn_pre(pila, 2);
                if (pr != 2) { ok = 0; break; }
                dx = pila[0];
                dy = pila[1];
            }
            if (!(dx >= 0.0 && dy >= 0.0 && dx < (double)P && dy < (double)P &&
                  floor(dx) == dx && floor(dy) == dy)) {
                ok = 0;
                break;
            }
            bx[k] = (uint16_t)dx;
            by[k] = (uint16_t)dy;
        }
        if (!ok) break;
        int n100 = 0, n96 = 0, n72 = 0, n64 = 0;
        int rem = m;
        if (jr->pm_b == 12u) {
            if (usa_mixto) {
                n100 = rem / 100;
                rem -= n100 * 100;
                n72 = rem / 72;
                rem -= n72 * 72;
            } else {
                n96 = rem / 96;
                rem -= n96 * 96;
            }
        } else if (usa_mixto) {
            n72 = rem / 72;
            rem -= n72 * 72;
        }
        n64 = (rem + 63) / 64;
        int pad = n100 * 100 + n96 * 96 + n72 * 72 + n64 * 64;
        for (int k = m; k < pad; k++) {
            bx[k] = 0;
            by[k] = 0;
        }
        for (int r0 = 0; r0 < R_par; r0 += TILE_R) {
            int r1 = r0 + TILE_R;
            if (r1 > R_par) r1 = R_par;
            int off = 0;
            for (int b = 0; b < n100; b++, off += 100)
                rondas_pm16_mixto100_b12_neon(jr, bx + off, by + off, r0, r1);
            for (int b = 0; b < n96; b++, off += 96)
                rondas_pm16_bloque96_b12_neon(jr, bx + off, by + off, r0, r1);
            for (int b = 0; b < n72; b++, off += 72)
                rondas_pm16_mixto72_neon(jr, bx + off, by + off, r0, r1);
            for (int b = 0; b < n64; b++, off += 64)
                rondas_pm16_bloque64_neon(jr, bx + off, by + off, r0, r1);
        }
        for (int k = 0; k < m; k++) {
            uint32_t xf = bx[k];
            uint32_t yf = by[k];
            if (xf >= P) xf -= P;
            if (yf >= P) yf -= P;
            if (R & 1) {
                uint32_t nxt = (xf + yf * yf + (uint32_t)jr->claves[R - 1]) % P;
                xf = yf;
                yf = nxt;
            }
            double pila[JIT_PILA_MAX + JIT_CONTADORES];
            pila[0] = (double)xf;
            pila[1] = (double)yf;
            int64_t prof = f->fn_post ? f->fn_post(pila, 2) : 2;
            if (prof < nout || prof > JIT_PILA_MAX) return -1;
            for (int c = 0; c < nout; c++)
                salida[(base + k) * nout + c] = pila[prof - nout + c];
        }
        base += m;
    }
    return base;
}

// Ruta rápida multisegmento en NEON uint16 para cadenas de Feistel con rondas
// cuadráticas/lineales y mezcla suma/XOR sobre módulos Barrett-16 o potencia de 2.
static int rondas_segs_neon_ok(const JitRondas *jr) {
    for (int s = 0; s < jr->n_segs; s++) {
        const RondaSeg *seg = &jr->segs[s];
        if (!seg->es_pow2 && !seg->bar16_ok) return 0;
    }
    return 1;
}

static int rondas_lote_segs_neon(JitFunc *f, const double *entrada, double *salida,
                                 int nout, int n) {
    const JitRondas *jr = f->rondas;
    const uint32_t P0 = jr->modulo;
    const RondaKC *kc = jr->kc;
    const uint8_t *fl = jr->flags;
    const int sin_pre = !f->fn_pre || jr->pre_es_cvi_id;
    enum { LOTE_MAX = 1008, BUF_CAP = 1088, TILE_R = 2048 };
    int base = 0;
    while (base < n) {
        int m = n - base;
        if (m > LOTE_MAX) m = LOTE_MAX;
        _Alignas(16) uint16_t bx[BUF_CAP], by[BUF_CAP];
        int ok = 1;
        for (int k = 0; k < m; k++) {
            double dx = entrada[(base + k) * 2 + 0];
            double dy = entrada[(base + k) * 2 + 1];
            if (sin_pre) {
                if (jr->hay_pre_cvi) { dx = trunc(dx); dy = trunc(dy); }
            } else {
                double pila[JIT_PILA_MAX + JIT_CONTADORES];
                pila[0] = dx;
                pila[1] = dy;
                int64_t pr = f->fn_pre(pila, 2);
                if (pr != 2) { ok = 0; break; }
                dx = pila[0];
                dy = pila[1];
            }
            if (!(dx >= 0.0 && dy >= 0.0 && dx < (double)P0 && dy < (double)P0 &&
                  floor(dx) == dx && floor(dy) == dy)) {
                ok = 0;
                break;
            }
            bx[k] = (uint16_t)dx;
            by[k] = (uint16_t)dy;
        }
        if (!ok) break;
        int n96 = m / 96;
        int n72 = m / 72;
        int r72 = m - n72 * 72;
        int n72_64 = (r72 + 63) / 64;
        int n96_64 = ((m - n96 * 96) + 63) / 64;
        int pad = n72 * 72 + n72_64 * 64;
        int pad96 = n96 * 96 + n96_64 * 64;
        if (pad96 > pad) pad = pad96;
        for (int k = m; k < pad; k++) { bx[k] = 0; by[k] = 0; }
        for (int s = 0; s < jr->n_segs; s++) {
            const RondaSeg *seg = &jr->segs[s];
            uint32_t P = seg->modulo;
            if (s > 0 && P < jr->segs[s - 1].modulo) {
                for (int k = 0; k < pad; k++) {
                    bx[k] = (uint16_t)(bx[k] % P);
                    by[k] = (uint16_t)(by[k] % P);
                }
            }
            int len = seg->fin - seg->ini;
            int fin_par = seg->ini + (len & ~1);
            for (int r0 = seg->ini; r0 < fin_par; r0 += TILE_R) {
                int r1 = r0 + TILE_R;
                if (r1 > fin_par) r1 = fin_par;
                if (seg->es_pow2) {
                    int off = 0;
                    for (int b = 0; b < n96; b++, off += 96)
                        rondas_pow2_bloque96_neon(kc, fl, bx + off, by + off, r0, r1);
                    for (int b = 0; b < n96_64; b++, off += 64)
                        rondas_pow2_bloque64_neon(kc, fl, bx + off, by + off, r0, r1);
                } else if (seg->bar16_ok == 2) {
                    int off = 0;
                    for (int b = 0; b < n72; b++, off += 72)
                        rondas_bar16_lazy_mixto72_neon(seg, kc, fl, bx + off, by + off, r0, r1);
                    for (int b = 0; b < n72_64; b++, off += 64)
                        rondas_bar16_bloque64_neon(seg, kc, fl, bx + off, by + off, r0, r1);
                } else {
                    int n64 = (m + 63) / 64;
                    for (int b = 0, off = 0; b < n64; b++, off += 64)
                        rondas_bar16_bloque64_neon(seg, kc, fl, bx + off, by + off, r0, r1);
                }
            }
            if (seg->bar16_ok == 2) {
                for (int k = 0; k < pad; k++) {
                    if (bx[k] >= P) bx[k] -= (uint16_t)P;
                    if (by[k] >= P) by[k] -= (uint16_t)P;
                }
            }
            if (len & 1) {
                int r = fin_par;
                uint8_t fr = fl[r];
                uint32_t kr = kc[r].k, cr = kc[r].c;
                int es_lin = (fr & RONDA_FLAG_LIN) != 0;
                int es_xor = (fr & RONDA_FLAG_XOR) != 0;
                for (int k = 0; k < pad; k++) {
                    uint32_t xi = bx[k], yi = by[k];
                    uint32_t val = (es_lin ? yi * cr : yi * yi) + kr;
                    uint32_t nxt = es_xor ? (xi ^ val) : (xi + val);
                    nxt = seg->es_pow2 ? (nxt & (P - 1u)) : (nxt % P);
                    bx[k] = (uint16_t)(seg->es_pow2 ? (yi & (P - 1u)) : yi);
                    by[k] = (uint16_t)nxt;
                }
            } else if (seg->es_pow2) {
                uint16_t mask = (uint16_t)(P - 1u);
                for (int k = 0; k < pad; k++) {
                    bx[k] &= mask;
                    by[k] &= mask;
                }
            }
        }
        for (int k = 0; k < m; k++) {
            double pila[JIT_PILA_MAX + JIT_CONTADORES];
            pila[0] = (double)bx[k];
            pila[1] = (double)by[k];
            int64_t prof = f->fn_post ? f->fn_post(pila, 2) : 2;
            if (prof < nout || prof > JIT_PILA_MAX) return -1;
            for (int c = 0; c < nout; c++)
                salida[(base + k) * nout + c] = pila[prof - nout + c];
        }
        base += m;
    }
    return base;
}
#endif

int jit_eval_lote(JitFunc *f, const double *entrada, int nin, double *salida, int nout, int n) {
#ifdef JIT_NATIVO
    if (!f || n <= 0) return -1;
    if (f->rondas && nin == 2) {
        if (!entrada || nout < 0 || (nout > 0 && !salida)) return -1;
        const uint32_t P = f->rondas->modulo;
        const int sin_pre = !f->fn_pre || f->rondas->pre_es_cvi_id;
        const int paso = 32;
        int inicio = 0;
#if defined(__ARM_NEON) && defined(__aarch64__)
        if (f->rondas->n_segs == 1 && f->rondas->segs[0].solo_quad &&
            f->rondas->segs[0].solo_add && f->rondas->pm16_ok) {
            inicio = rondas_lote_pm16_neon(f, entrada, salida, nout, n);
            if (inicio < 0) return -1;
        } else if (rondas_segs_neon_ok(f->rondas)) {
            inicio = rondas_lote_segs_neon(f, entrada, salida, nout, n);
            if (inicio < 0) return -1;
        }
#endif
        for (int i = inicio; i < n; i += paso) {
            const int rem = n - i;
            const int ancho = rem >= paso ? paso : rem;
            uint32_t vx[32], vy[32];
            int ok_b = 1;
            for (int k = 0; k < ancho; k++) {
                if (sin_pre) {
                    double dx = entrada[(i + k) * 2 + 0];
                    double dy = entrada[(i + k) * 2 + 1];
                    if (f->rondas->hay_pre_cvi) { dx = trunc(dx); dy = trunc(dy); }
                    if (!(dx >= 0.0 && dy >= 0.0 && dx < (double)P && dy < (double)P &&
                          floor(dx) == dx && floor(dy) == dy)) {
                        ok_b = 0;
                        break;
                    }
                    vx[k] = (uint32_t)dx;
                    vy[k] = (uint32_t)dy;
                } else {
                    double pila[JIT_PILA_MAX + JIT_CONTADORES];
                    pila[0] = entrada[(i + k) * 2 + 0];
                    pila[1] = entrada[(i + k) * 2 + 1];
                    int64_t pr = f->fn_pre(pila, 2);
                    if (pr != 2 || !(pila[0] >= 0.0 && pila[1] >= 0.0 &&
                        pila[0] < (double)P && pila[1] < (double)P &&
                        floor(pila[0]) == pila[0] && floor(pila[1]) == pila[1])) {
                        ok_b = 0;
                        break;
                    }
                    vx[k] = (uint32_t)pila[0];
                    vy[k] = (uint32_t)pila[1];
                }
            }
            if (ok_b) {
                // La cola (ancho < paso) se rellena con 0 y se evalúa igualmente
                // en SIMD; solo se usan las ancho primeras salidas.
                for (int k = ancho; k < paso; k++) { vx[k] = 0; vy[k] = 0; }
                rondas_eval_bloque32(f->rondas, vx, vy);
                for (int k = 0; k < ancho; k++) {
                    double pila[JIT_PILA_MAX + JIT_CONTADORES];
                    pila[0] = (double)vx[k];
                    pila[1] = (double)vy[k];
                    int64_t prof = f->fn_post ? f->fn_post(pila, 2) : 2;
                    if (prof < nout || prof > JIT_PILA_MAX) return -1;
                    for (int c = 0; c < nout; c++)
                        salida[(i + k) * nout + c] = pila[prof - nout + c];
                }
            } else {
                for (int k = 0; k < ancho; k++)
                    if (jit_eval(f, entrada + (i + k) * 2, 2, salida + (i + k) * nout, nout) != 0)
                        return -1;
            }
        }
        return 0;
    }
    if (f->tiene_plan && nin == 2) {
        if (!entrada || nout < 0 || (nout > 0 && !salida)) return -1;
        int inicio = 0;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        // Cuatro píxeles a la vez si el segundo tramo es el bucle
        // cuadrático-trigonométrico en modo 2, el filtro de cuadrante está
        // activo y la máquina tiene AVX2.
        if (n >= 4 && f->n_tramos_plan == 1 && !f->fn_plan[0] && f->planes[0] &&
            f->planes[0]->quad_puro.activo && __builtin_cpu_supports("avx2")) {
            inicio = lote_quad_puro_4(f, entrada, salida, nout, n);
            if (inicio < 0) return -1;
        } else if (n >= 4 && f->n_tramos_plan == 2 && !f->fn_plan[1] && f->planes[0] &&
            f->planes[1] && f->planes[1]->quad.activo && f->planes[1]->quad.modo2 &&
            __builtin_cpu_supports("avx2")) {
            const double u_chk = f->planes[1]->quad.u - 1e-12;
            if (u_chk > 0.707107 && u_chk < 1.0) {
                const double max_frac = acos(u_chk) * (2.0 / JIT_PI) + 1e-9;
                inicio = lote_quad_4(f, max_frac, entrada, salida, nout, n);
                if (inicio < 0) return -1;
            }
        }
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
        // Cuatro píxeles a la vez con doble vector NEON en ARM64 y cola de dos
        // píxeles con lote_quad_2; misma guarda de cuadrante que en AVX2.
        if (n >= 4 && f->n_tramos_plan == 1 && !f->fn_plan[0] && f->planes[0] &&
            f->planes[0]->quad_puro.activo) {
            inicio = lote_quad_puro_4_neon(f, entrada, salida, nout, n);
            if (inicio < 0) return -1;
        } else if (n >= 2 && f->n_tramos_plan == 2 && !f->fn_plan[1] && f->planes[0] &&
            f->planes[1] && f->planes[1]->quad.activo && f->planes[1]->quad.modo2) {
            const double u_chk = f->planes[1]->quad.u - 1e-12;
            if (u_chk > 0.707107 && u_chk < 1.0) {
                const double max_frac = acos(u_chk) * (2.0 / JIT_PI) + 1e-9;
                if (n >= 4) {
                    inicio = lote_quad_4_neon(f, max_frac, entrada, salida, nout, n);
                    if (inicio < 0) return -1;
                }
                if (n - inicio >= 2) {
                    int h2 = lote_quad_2(f, max_frac, entrada + inicio * 2,
                                         salida + inicio * nout, nout, n - inicio);
                    if (h2 < 0) return -1;
                    inicio += h2;
                }
            }
        }
#endif
        // Camino rápido: los n puntos con el mismo bucle que ejecutar_nativa,
        // sin repetir las comprobaciones de jit_eval en cada llamada.
        double pila[JIT_PILA_MAX + JIT_CONTADORES];
        for (int i = inicio; i < n; i++) {
            pila[0] = entrada[i * 2];
            pila[1] = entrada[i * 2 + 1];
            int64_t prof = f->fn_pre ? f->fn_pre(pila, 2) : 2;
            if (prof < 0 || prof > JIT_PILA_MAX) return -1;
            for (int t = 0; t < f->n_tramos_plan; t++) {
                prof = f->fn_plan[t]
                           ? f->fn_plan[t](pila, prof)
                           : ejecutar_simb_plan(f->planes[t], pila, prof, f->plan_reps[t]);
                if (prof < 0 || prof > JIT_PILA_MAX) return -1;
                if (f->fn_entre[t]) {
                    prof = f->fn_entre[t](pila, prof);
                    if (prof < 0 || prof > JIT_PILA_MAX) return -1;
                }
            }
            if (f->fn_post) prof = f->fn_post(pila, prof);
            if (prof < 0 || prof > JIT_PILA_MAX || prof < nout) return -1;
            for (int c = 0; c < nout; c++)
                salida[i * nout + c] = pila[prof - nout + c];
        }
        return 0;
    }
    for (int i = 0; i < n; i++) {
        if (jit_eval(f, entrada + i * nin, nin, salida + i * nout, nout) != 0) return -1;
    }
    return 0;
#else
    (void)f; (void)entrada; (void)nin; (void)salida; (void)nout; (void)n;
    return -1;
#endif
}

void jit_libre(JitFunc *f) {
    if (!f) return;
#ifdef JIT_NATIVO
    if (f->memoria) {
        munmap(f->memoria, f->tam);
        f->memoria = NULL;
    }
    if (f->mem_pre) {
        munmap(f->mem_pre, f->tam_pre);
        f->mem_pre = NULL;
    }
    if (f->mem_post) {
        munmap(f->mem_post, f->tam_post);
        f->mem_post = NULL;
    }
    for (int t = 0; t < JIT_PLAN_TRAMOS_MAX; t++) {
        if (f->mem_plan[t]) {
            munmap(f->mem_plan[t], f->tam_plan[t]);
            f->mem_plan[t] = NULL;
        }
        if (f->mem_entre[t]) {
            munmap(f->mem_entre[t], f->tam_entre[t]);
            f->mem_entre[t] = NULL;
        }
        free(f->planes[t]);
        f->planes[t] = NULL;
    }
    if (f->rondas) {
        rondas_libre(f->rondas);
        f->rondas = NULL;
    }
#endif
    free(f);
}

#ifdef ANACLETO_PRUEBAS
int jit_bucles(const JitFunc *f) { return f ? f->bucles : 0; }
#endif
