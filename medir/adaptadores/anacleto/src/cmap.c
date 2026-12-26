// Parser de CMaps PDF (ISO 32000-1 §9.7.6 y §9.10.3).
//
// Los rangos de cidrange y bfrange se guardan como intervalos (lo, hi, base) sin
// expandirlos, de modo que un rango de 4.300 millones de códigos ocupa una sola
// entrada y se analiza en O(1). Los tokens hexadecimales o numéricos excesivos
// se saltan consumiéndolos en O(n) sin desbordar ni bucles infinitos.

#include "cmap.h"

#include <stdlib.h>
#include <string.h>

#define CMAP_MAX_CODESPACE 256u
#define CMAP_MAX_ENTRADAS 65536u
#define CMAP_MAX_HEX_BYTES 64u
#define CMAP_MAX_POOL ((size_t)1u << 20)

typedef struct {
    uint8_t lo[4];
    uint8_t hi[4];
    uint8_t len;  // 1..4
} CMapEspacio;

typedef struct {
    uint32_t lo;
    uint32_t hi;
    uint32_t base;
    uint8_t len;  // 1..4
} CMapCidRango;

typedef struct {
    uint32_t lo;
    uint32_t hi;
    uint32_t val;      // escalar Unicode si dst_len == 0; offset en pool si dst_len > 0
    uint16_t dst_len;  // 0 = escalar único, >0 = longitud en bytes UTF-16BE en pool
} CMapBfRango;

struct CMap {
    int identidad;
    int wmode;

    CMapEspacio *espacios;
    size_t n_espacios, cap_espacios;

    CMapCidRango *cid_chars;
    size_t n_cid_chars, cap_cid_chars;
    CMapCidRango *cid_rangos;
    size_t n_cid_rangos, cap_cid_rangos;
    int cid_rangos_disjuntos;

    CMapBfRango *bf_chars;
    size_t n_bf_chars, cap_bf_chars;
    CMapBfRango *bf_rangos;
    size_t n_bf_rangos, cap_bf_rangos;
    int bf_rangos_disjuntos;

    uint8_t *pool;
    size_t n_pool, cap_pool;
};

// ------------------------------------------------------------------ utilidades

static uint32_t bytes_a_u32(const uint8_t *b, size_t len) {
    uint32_t v = 0;
    for (size_t i = 0; i < len; i++) v = (v << 8) | b[i];
    return v;
}

static int es_blanco(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\0';
}

static int es_delim(uint8_t c) {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '/' || c == '%';
}

static int hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int reserva_array(void **ptr, size_t *cap, size_t n, size_t elem_tam) {
    if (n < *cap) return 0;
    size_t nc = *cap ? *cap * 2 : 16;
    if (nc < n + 1) nc = n + 1;
    if (nc > SIZE_MAX / elem_tam) return -1;
    void *np = realloc(*ptr, nc * elem_tam);
    if (!np) return -1;
    *ptr = np;
    *cap = nc;
    return 0;
}

// ------------------------------------------------------------------ tokenizador

typedef enum {
    TOK_EOF = 0,
    TOK_HEX,
    TOK_STR,
    TOK_NOMBRE,
    TOK_NUM,
    TOK_KW,
    TOK_COR_A,   // [
    TOK_COR_C,   // ]
    TOK_DIC_A,   // <<
    TOK_DIC_C,   // >>
    TOK_OTRO,
} TokTipo;

typedef struct {
    TokTipo tipo;
    uint8_t bytes[CMAP_MAX_HEX_BYTES];
    size_t nbytes;
    char nombre[64];
    uint64_t num;
    int negativo;
    int demasiado_largo;
} Token;

static void salta_espacios_y_comentarios(const uint8_t **p, const uint8_t *fin) {
    while (*p < fin) {
        uint8_t c = **p;
        if (es_blanco(c)) {
            (*p)++;
        } else if (c == '%') {
            while (*p < fin && **p != '\n' && **p != '\r') (*p)++;
        } else {
            break;
        }
    }
}

static Token siguiente_token(const uint8_t **p, const uint8_t *fin) {
    Token tok;
    memset(&tok, 0, sizeof tok);
    salta_espacios_y_comentarios(p, fin);
    if (*p >= fin) {
        tok.tipo = TOK_EOF;
        return tok;
    }
    uint8_t c = **p;
    if (c == '<') {
        if (*p + 1 < fin && (*p)[1] == '<') {
            *p += 2;
            tok.tipo = TOK_DIC_A;
            return tok;
        }
        (*p)++;
        tok.tipo = TOK_HEX;
        int hi = -1;
        while (*p < fin) {
            uint8_t ch = *(*p)++;
            if (ch == '>') break;
            if (es_blanco(ch)) continue;
            int v = hex_val(ch);
            if (v < 0) {
                tok.demasiado_largo = 1;
                continue;
            }
            if (hi < 0) {
                hi = v;
            } else {
                if (tok.nbytes < CMAP_MAX_HEX_BYTES)
                    tok.bytes[tok.nbytes++] = (uint8_t)((hi << 4) | v);
                else
                    tok.demasiado_largo = 1;
                hi = -1;
            }
        }
        if (hi >= 0) {
            // ISO 32000-1 §7.3.4.3: último dígito impar se rellena con 0.
            if (tok.nbytes < CMAP_MAX_HEX_BYTES)
                tok.bytes[tok.nbytes++] = (uint8_t)(hi << 4);
            else
                tok.demasiado_largo = 1;
        }
        return tok;
    }
    if (c == '>') {
        if (*p + 1 < fin && (*p)[1] == '>') {
            *p += 2;
            tok.tipo = TOK_DIC_C;
            return tok;
        }
        (*p)++;
        tok.tipo = TOK_OTRO;
        return tok;
    }
    if (c == '(') {
        (*p)++;
        tok.tipo = TOK_STR;
        int prof = 1;
        while (*p < fin && prof > 0) {
            uint8_t ch = *(*p)++;
            if (ch == '\\') {
                if (*p < fin) (*p)++;
            } else if (ch == '(') {
                prof++;
            } else if (ch == ')') {
                prof--;
            }
        }
        return tok;
    }
    if (c == '[') {
        (*p)++;
        tok.tipo = TOK_COR_A;
        return tok;
    }
    if (c == ']') {
        (*p)++;
        tok.tipo = TOK_COR_C;
        return tok;
    }
    if (c == '/') {
        (*p)++;
        tok.tipo = TOK_NOMBRE;
        size_t len = 0;
        while (*p < fin && !es_blanco(**p) && !es_delim(**p)) {
            if (len + 1 < sizeof tok.nombre) tok.nombre[len++] = (char)**p;
            (*p)++;
        }
        tok.nombre[len] = '\0';
        return tok;
    }
    if (c == '{' || c == '}' || c == ')') {
        (*p)++;
        tok.tipo = TOK_OTRO;
        return tok;
    }

    // Número o palabra clave.
    const uint8_t *ini = *p;
    size_t len = 0;
    while (*p < fin && !es_blanco(**p) && !es_delim(**p)) {
        if (len + 1 < sizeof tok.nombre) tok.nombre[len++] = (char)**p;
        else tok.demasiado_largo = 1;
        (*p)++;
    }
    tok.nombre[len] = '\0';
    size_t total = (size_t)(*p - ini);
    size_t idx = 0;
    int neg = 0;
    if (total > 0 && (ini[0] == '+' || ini[0] == '-')) {
        neg = (ini[0] == '-');
        idx = 1;
    }
    if (idx < total) {
        int todo_dig = 1;
        uint64_t val = 0;
        int desborde = 0;
        for (size_t i = idx; i < total; i++) {
            uint8_t d = ini[i];
            if (d < '0' || d > '9') {
                todo_dig = 0;
                break;
            }
            if (!desborde) {
                if (val > (UINT64_MAX - (uint64_t)(d - '0')) / 10u) desborde = 1;
                else val = val * 10u + (uint64_t)(d - '0');
            }
        }
        if (todo_dig) {
            tok.tipo = TOK_NUM;
            tok.num = val;
            tok.negativo = neg;
            if (desborde) tok.demasiado_largo = 1;
            return tok;
        }
    }
    tok.tipo = TOK_KW;
    return tok;
}

static int es_fin_seccion(const Token *t, const char *fin_kw) {
    return t->tipo == TOK_EOF ||
           (t->tipo == TOK_KW &&
            (strcmp(t->nombre, fin_kw) == 0 || strcmp(t->nombre, "endcmap") == 0));
}

// ------------------------------------------------------------------ inserción

static int cmap_agrega_espacio(CMap *cm, const Token *lo, const Token *hi) {
    if (cm->n_espacios >= CMAP_MAX_CODESPACE) return 0;
    if (lo->demasiado_largo || hi->demasiado_largo) return 0;
    if (lo->nbytes < 1 || lo->nbytes > 4 || lo->nbytes != hi->nbytes) return 0;
    for (size_t j = 0; j < lo->nbytes; j++)
        if (lo->bytes[j] > hi->bytes[j]) return 0;
    if (reserva_array((void **)&cm->espacios, &cm->cap_espacios, cm->n_espacios,
                      sizeof *cm->espacios) != 0)
        return -1;
    CMapEspacio *e = &cm->espacios[cm->n_espacios++];
    memset(e, 0, sizeof *e);
    e->len = (uint8_t)lo->nbytes;
    memcpy(e->lo, lo->bytes, lo->nbytes);
    memcpy(e->hi, hi->bytes, hi->nbytes);
    return 0;
}

static int cmap_agrega_cid(CMap *cm, uint32_t lo, uint32_t hi, uint8_t len, uint32_t base) {
    if (lo > hi || len < 1 || len > 4) return 0;
    if (cm->n_cid_chars + cm->n_cid_rangos >= CMAP_MAX_ENTRADAS) return 0;
    if (lo == hi) {
        if (reserva_array((void **)&cm->cid_chars, &cm->cap_cid_chars, cm->n_cid_chars,
                          sizeof *cm->cid_chars) != 0)
            return -1;
        cm->cid_chars[cm->n_cid_chars++] = (CMapCidRango){lo, hi, base, len};
    } else {
        if (reserva_array((void **)&cm->cid_rangos, &cm->cap_cid_rangos, cm->n_cid_rangos,
                          sizeof *cm->cid_rangos) != 0)
            return -1;
        cm->cid_rangos[cm->n_cid_rangos++] = (CMapCidRango){lo, hi, base, len};
    }
    return 0;
}

static int cmap_agrega_bf(CMap *cm, uint32_t lo, uint32_t hi, const Token *dst) {
    if (lo > hi || dst->demasiado_largo || dst->nbytes == 0) return 0;
    if (cm->n_bf_chars + cm->n_bf_rangos >= CMAP_MAX_ENTRADAS) return 0;

    uint32_t val = 0;
    uint16_t dst_len = 0;
    if (dst->nbytes == 1) {
        val = dst->bytes[0];
    } else if (dst->nbytes == 2) {
        val = ((uint32_t)dst->bytes[0] << 8) | dst->bytes[1];
        if (val >= 0xD800u && val <= 0xDFFFu) return 0;
    } else if (dst->nbytes == 4) {
        uint32_t w1 = ((uint32_t)dst->bytes[0] << 8) | dst->bytes[1];
        uint32_t w2 = ((uint32_t)dst->bytes[2] << 8) | dst->bytes[3];
        if (w1 >= 0xD800u && w1 <= 0xDBFFu && w2 >= 0xDC00u && w2 <= 0xDFFFu) {
            val = 0x10000u + ((w1 - 0xD800u) << 10) + (w2 - 0xDC00u);
        } else {
            dst_len = 4;
        }
    } else {
        dst_len = (uint16_t)dst->nbytes;
    }

    if (dst_len > 0) {
        if (dst_len > CMAP_MAX_POOL - cm->n_pool) return 0;
        if (cm->n_pool + dst_len > cm->cap_pool) {
            size_t nc = cm->cap_pool ? cm->cap_pool * 2 : 256;
            while (nc < cm->n_pool + dst_len) {
                if (nc > SIZE_MAX / 2) return -1;
                nc *= 2;
            }
            if (nc > CMAP_MAX_POOL) nc = CMAP_MAX_POOL;
            uint8_t *np = (uint8_t *)realloc(cm->pool, nc);
            if (!np) return -1;
            cm->pool = np;
            cm->cap_pool = nc;
        }
        val = (uint32_t)cm->n_pool;
        memcpy(cm->pool + cm->n_pool, dst->bytes, dst_len);
        cm->n_pool += dst_len;
    }

    if (lo == hi) {
        if (reserva_array((void **)&cm->bf_chars, &cm->cap_bf_chars, cm->n_bf_chars,
                          sizeof *cm->bf_chars) != 0)
            return -1;
        cm->bf_chars[cm->n_bf_chars++] = (CMapBfRango){lo, hi, val, dst_len};
    } else {
        if (reserva_array((void **)&cm->bf_rangos, &cm->cap_bf_rangos, cm->n_bf_rangos,
                          sizeof *cm->bf_rangos) != 0)
            return -1;
        cm->bf_rangos[cm->n_bf_rangos++] = (CMapBfRango){lo, hi, val, dst_len};
    }
    return 0;
}

// ------------------------------------------------------------------ ordenación

static int cmp_cid_char(const void *a, const void *b) {
    const CMapCidRango *x = (const CMapCidRango *)a;
    const CMapCidRango *y = (const CMapCidRango *)b;
    if (x->len != y->len) return (int)x->len - (int)y->len;
    if (x->lo < y->lo) return -1;
    if (x->lo > y->lo) return 1;
    return 0;
}

static int cmp_bf_rango(const void *a, const void *b) {
    const CMapBfRango *x = (const CMapBfRango *)a;
    const CMapBfRango *y = (const CMapBfRango *)b;
    if (x->lo < y->lo) return -1;
    if (x->lo > y->lo) return 1;
    if (x->hi < y->hi) return -1;
    if (x->hi > y->hi) return 1;
    return 0;
}

static void cmap_prepara_indices(CMap *cm) {
    if (cm->n_cid_chars > 1)
        qsort(cm->cid_chars, cm->n_cid_chars, sizeof *cm->cid_chars, cmp_cid_char);
    if (cm->n_cid_rangos > 1) {
        // Comprueba si los rangos son disjuntos por (len, lo..hi); solo entonces
        // los ordena para búsqueda binaria, preservando orden en solapamientos.
        CMapCidRango *copia =
            (CMapCidRango *)malloc(cm->n_cid_rangos * sizeof *copia);
        if (copia) {
            memcpy(copia, cm->cid_rangos, cm->n_cid_rangos * sizeof *copia);
            qsort(copia, cm->n_cid_rangos, sizeof *copia, cmp_cid_char);
            int disj = 1;
            for (size_t i = 1; i < cm->n_cid_rangos; i++) {
                if (copia[i - 1].len == copia[i].len && copia[i - 1].hi >= copia[i].lo) {
                    disj = 0;
                    break;
                }
            }
            if (disj) {
                free(cm->cid_rangos);
                cm->cid_rangos = copia;
                cm->cap_cid_rangos = cm->n_cid_rangos;
                cm->cid_rangos_disjuntos = 1;
            } else {
                free(copia);
            }
        }
    } else if (cm->n_cid_rangos == 1) {
        cm->cid_rangos_disjuntos = 1;
    }

    if (cm->n_bf_chars > 1)
        qsort(cm->bf_chars, cm->n_bf_chars, sizeof *cm->bf_chars, cmp_bf_rango);
    if (cm->n_bf_rangos > 1) {
        CMapBfRango *copia =
            (CMapBfRango *)malloc(cm->n_bf_rangos * sizeof *copia);
        if (copia) {
            memcpy(copia, cm->bf_rangos, cm->n_bf_rangos * sizeof *copia);
            qsort(copia, cm->n_bf_rangos, sizeof *copia, cmp_bf_rango);
            int disj = 1;
            for (size_t i = 1; i < cm->n_bf_rangos; i++) {
                if (copia[i - 1].hi >= copia[i].lo) {
                    disj = 0;
                    break;
                }
            }
            if (disj) {
                free(cm->bf_rangos);
                cm->bf_rangos = copia;
                cm->cap_bf_rangos = cm->n_bf_rangos;
                cm->bf_rangos_disjuntos = 1;
            } else {
                free(copia);
            }
        }
    } else if (cm->n_bf_rangos == 1) {
        cm->bf_rangos_disjuntos = 1;
    }
}

// ------------------------------------------------------------------ secciones

static int parse_codespacerange(CMap *cm, const uint8_t **p, const uint8_t *fin) {
    for (;;) {
        Token t1 = siguiente_token(p, fin);
        if (es_fin_seccion(&t1, "endcodespacerange")) break;
        if (t1.tipo != TOK_HEX) continue;
        const uint8_t *g = *p;
        Token t2 = siguiente_token(p, fin);
        if (es_fin_seccion(&t2, "endcodespacerange")) break;
        if (t2.tipo != TOK_HEX) {
            *p = g;
            continue;
        }
        if (cmap_agrega_espacio(cm, &t1, &t2) != 0) return -1;
    }
    return 0;
}

static int parse_cidchar(CMap *cm, const uint8_t **p, const uint8_t *fin) {
    for (;;) {
        Token cod = siguiente_token(p, fin);
        if (es_fin_seccion(&cod, "endcidchar")) break;
        if (cod.tipo != TOK_HEX) continue;
        const uint8_t *g = *p;
        Token cid = siguiente_token(p, fin);
        if (es_fin_seccion(&cid, "endcidchar")) break;
        if (cid.tipo != TOK_NUM) {
            *p = g;
            continue;
        }
        if (!cod.demasiado_largo && cod.nbytes >= 1 && cod.nbytes <= 4 &&
            !cid.negativo && !cid.demasiado_largo && cid.num <= UINT32_MAX) {
            uint32_t v = bytes_a_u32(cod.bytes, cod.nbytes);
            if (cmap_agrega_cid(cm, v, v, (uint8_t)cod.nbytes, (uint32_t)cid.num) != 0)
                return -1;
        }
    }
    return 0;
}

static int parse_cidrange(CMap *cm, const uint8_t **p, const uint8_t *fin) {
    for (;;) {
        Token lo = siguiente_token(p, fin);
        if (es_fin_seccion(&lo, "endcidrange")) break;
        if (lo.tipo != TOK_HEX) continue;
        const uint8_t *g1 = *p;
        Token hi = siguiente_token(p, fin);
        if (es_fin_seccion(&hi, "endcidrange")) break;
        if (hi.tipo != TOK_HEX) {
            *p = g1;
            continue;
        }
        const uint8_t *g2 = *p;
        Token cid = siguiente_token(p, fin);
        if (es_fin_seccion(&cid, "endcidrange")) break;
        if (cid.tipo != TOK_NUM) {
            *p = g2;
            continue;
        }
        if (!lo.demasiado_largo && !hi.demasiado_largo &&
            lo.nbytes >= 1 && lo.nbytes <= 4 && lo.nbytes == hi.nbytes &&
            !cid.negativo && !cid.demasiado_largo && cid.num <= UINT32_MAX) {
            uint32_t lv = bytes_a_u32(lo.bytes, lo.nbytes);
            uint32_t hv = bytes_a_u32(hi.bytes, hi.nbytes);
            if (lv <= hv) {
                if (cmap_agrega_cid(cm, lv, hv, (uint8_t)lo.nbytes, (uint32_t)cid.num) != 0)
                    return -1;
            }
        }
    }
    return 0;
}

static int parse_bfchar(CMap *cm, const uint8_t **p, const uint8_t *fin) {
    for (;;) {
        Token cod = siguiente_token(p, fin);
        if (es_fin_seccion(&cod, "endbfchar")) break;
        if (cod.tipo != TOK_HEX) continue;
        const uint8_t *g = *p;
        Token dst = siguiente_token(p, fin);
        if (es_fin_seccion(&dst, "endbfchar")) break;
        if (dst.tipo != TOK_HEX) {
            *p = g;
            continue;
        }
        if (!cod.demasiado_largo && cod.nbytes >= 1 && cod.nbytes <= 4) {
            uint32_t v = bytes_a_u32(cod.bytes, cod.nbytes);
            if (cmap_agrega_bf(cm, v, v, &dst) != 0) return -1;
        }
    }
    return 0;
}

static int parse_bfrange(CMap *cm, const uint8_t **p, const uint8_t *fin) {
    for (;;) {
        Token lo = siguiente_token(p, fin);
        if (es_fin_seccion(&lo, "endbfrange")) break;
        if (lo.tipo != TOK_HEX) continue;
        const uint8_t *g1 = *p;
        Token hi = siguiente_token(p, fin);
        if (es_fin_seccion(&hi, "endbfrange")) break;
        if (hi.tipo != TOK_HEX) {
            *p = g1;
            continue;
        }
        int valido = (!lo.demasiado_largo && !hi.demasiado_largo &&
                      lo.nbytes >= 1 && lo.nbytes <= 4 && lo.nbytes == hi.nbytes);
        uint32_t lv = valido ? bytes_a_u32(lo.bytes, lo.nbytes) : 0;
        uint32_t hv = valido ? bytes_a_u32(hi.bytes, hi.nbytes) : 0;
        if (lv > hv) valido = 0;

        const uint8_t *g2 = *p;
        Token dst = siguiente_token(p, fin);
        if (es_fin_seccion(&dst, "endbfrange")) break;
        if (dst.tipo == TOK_HEX) {
            if (valido && cmap_agrega_bf(cm, lv, hv, &dst) != 0) return -1;
        } else if (dst.tipo == TOK_COR_A) {
            uint64_t j = 0;
            uint64_t span = valido ? (uint64_t)hv - (uint64_t)lv : 0;
            for (;;) {
                Token elem = siguiente_token(p, fin);
                if (elem.tipo == TOK_EOF || elem.tipo == TOK_COR_C) break;
                if (elem.tipo == TOK_HEX && valido && j <= span) {
                    uint32_t cod = lv + (uint32_t)j;
                    if (cmap_agrega_bf(cm, cod, cod, &elem) != 0) return -1;
                }
                if (j < UINT64_MAX) j++;
            }
        } else {
            *p = g2;
        }
    }
    return 0;
}

// ------------------------------------------------------------------ API pública

CMap *cmap_identidad(int wmode) {
    CMap *cm = (CMap *)calloc(1, sizeof *cm);
    if (!cm) return NULL;
    cm->identidad = 1;
    cm->wmode = wmode ? 1 : 0;
    return cm;
}

CMap *cmap_identidad_1byte(int wmode) {
    CMap *cm = (CMap *)calloc(1, sizeof *cm);
    if (!cm) return NULL;
    cm->identidad = 2;
    cm->wmode = wmode ? 1 : 0;
    return cm;
}

static int coincide_nombre(const uint8_t *s, size_t n, const char *lit) {
    size_t l = strlen(lit);
    return n == l && memcmp(s, lit, l) == 0;
}

CMap *cmap_parse(const uint8_t *datos, size_t n) {
    if (!datos || n == 0) return NULL;
    const uint8_t *p = datos;
    const uint8_t *fin = datos + n;
    while (p < fin && es_blanco(*p)) p++;
    while (fin > p && es_blanco(fin[-1])) fin--;
    size_t tn = (size_t)(fin - p);
    if (coincide_nombre(p, tn, "Identity-H") || coincide_nombre(p, tn, "/Identity-H"))
        return cmap_identidad(0);
    if (coincide_nombre(p, tn, "Identity-V") || coincide_nombre(p, tn, "/Identity-V"))
        return cmap_identidad(1);
    if (coincide_nombre(p, tn, "OneByteIdentityH") || coincide_nombre(p, tn, "/OneByteIdentityH"))
        return cmap_identidad_1byte(0);

    CMap *cm = (CMap *)calloc(1, sizeof *cm);
    if (!cm) return NULL;
    int es_cmap = 0;
    while (p < fin) {
        Token tok = siguiente_token(&p, fin);
        if (tok.tipo == TOK_EOF) break;
        if (tok.tipo == TOK_NOMBRE && strcmp(tok.nombre, "WMode") == 0) {
            const uint8_t *g = p;
            Token val = siguiente_token(&p, fin);
            if (val.tipo == TOK_NUM) {
                cm->wmode = (val.num != 0 || val.negativo) ? 1 : 0;
                es_cmap = 1;
            } else {
                p = g;
            }
            continue;
        }
        if (tok.tipo != TOK_KW) continue;
        if (strcmp(tok.nombre, "begincmap") == 0) {
            es_cmap = 1;
        } else if (strcmp(tok.nombre, "begincodespacerange") == 0) {
            es_cmap = 1;
            if (parse_codespacerange(cm, &p, fin) != 0) goto fallo;
        } else if (strcmp(tok.nombre, "begincidchar") == 0) {
            es_cmap = 1;
            if (parse_cidchar(cm, &p, fin) != 0) goto fallo;
        } else if (strcmp(tok.nombre, "begincidrange") == 0) {
            es_cmap = 1;
            if (parse_cidrange(cm, &p, fin) != 0) goto fallo;
        } else if (strcmp(tok.nombre, "beginbfchar") == 0) {
            es_cmap = 1;
            if (parse_bfchar(cm, &p, fin) != 0) goto fallo;
        } else if (strcmp(tok.nombre, "beginbfrange") == 0) {
            es_cmap = 1;
            if (parse_bfrange(cm, &p, fin) != 0) goto fallo;
        }
    }
    if (!es_cmap) goto fallo;
    cmap_prepara_indices(cm);
    return cm;

fallo:
    cmap_libre(cm);
    return NULL;
}

void cmap_libre(CMap *cm) {
    if (!cm) return;
    free(cm->espacios);
    free(cm->cid_chars);
    free(cm->cid_rangos);
    free(cm->bf_chars);
    free(cm->bf_rangos);
    free(cm->pool);
    free(cm);
}

int cmap_wmode(const CMap *cm) {
    return cm ? cm->wmode : 0;
}

static int cmap_busca_cid(const CMap *cm, uint32_t cod, uint8_t len, uint32_t *cid_out) {
    // Primero coincidencia exacta (cidchar / cidrange de un solo código).
    size_t lo = 0, hi = cm->n_cid_chars;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const CMapCidRango *e = &cm->cid_chars[mid];
        if (e->len < len || (e->len == len && e->lo < cod)) lo = mid + 1;
        else if (e->len > len || e->lo > cod) hi = mid;
        else {
            if (cid_out) *cid_out = e->base;
            return 1;
        }
    }
    if (cm->cid_rangos_disjuntos) {
        lo = 0;
        hi = cm->n_cid_rangos;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            const CMapCidRango *r = &cm->cid_rangos[mid];
            if (r->len < len || (r->len == len && r->hi < cod)) lo = mid + 1;
            else if (r->len > len || r->lo > cod) hi = mid;
            else {
                uint64_t v = (uint64_t)r->base + (uint64_t)(cod - r->lo);
                if (v > UINT32_MAX) return 0;
                if (cid_out) *cid_out = (uint32_t)v;
                return 1;
            }
        }
    } else {
        for (size_t i = cm->n_cid_rangos; i-- > 0;) {
            const CMapCidRango *r = &cm->cid_rangos[i];
            if (r->len == len && cod >= r->lo && cod <= r->hi) {
                uint64_t v = (uint64_t)r->base + (uint64_t)(cod - r->lo);
                if (v > UINT32_MAX) return 0;
                if (cid_out) *cid_out = (uint32_t)v;
                return 1;
            }
        }
    }
    return 0;
}

int cmap_decodificar(const CMap *cm, const uint8_t *s, size_t n, uint32_t *cid_out,
                     size_t *consumidos) {
    if (cid_out) *cid_out = 0;
    if (consumidos) *consumidos = 0;
    if (!cm || !s || n == 0) return 0;
    if (cm->identidad == 2) {
        if (cid_out) *cid_out = (uint32_t)s[0];
        if (consumidos) *consumidos = 1;
        return 1;
    }
    if (cm->identidad) {
        if (n >= 2) {
            if (cid_out) *cid_out = ((uint32_t)s[0] << 8) | s[1];
            if (consumidos) *consumidos = 2;
            return 1;
        }
        if (consumidos) *consumidos = 1;
        return 0;
    }

    uint8_t mejor_len = 0;
    for (uint8_t l = 1; l <= 4 && l <= n && mejor_len == 0; l++) {
        for (size_t i = 0; i < cm->n_espacios; i++) {
            const CMapEspacio *e = &cm->espacios[i];
            if (e->len != l) continue;
            int dentro = 1;
            for (uint8_t j = 0; j < l; j++) {
                if (s[j] < e->lo[j] || s[j] > e->hi[j]) {
                    dentro = 0;
                    break;
                }
            }
            if (dentro) {
                mejor_len = l;
                break;
            }
        }
    }
    if (mejor_len == 0) {
        if (consumidos) *consumidos = 1;
        return 0;
    }
    if (consumidos) *consumidos = mejor_len;
    uint32_t cod = bytes_a_u32(s, mejor_len);
    return cmap_busca_cid(cm, cod, mejor_len, cid_out);
}

static int cmap_bf_resuelve(const CMap *cm, const CMapBfRango *r, uint32_t cod,
                            uint32_t *uni_out, int max_uni) {
    uint32_t off = cod - r->lo;
    if (r->dst_len == 0) {
        uint64_t u = (uint64_t)r->val + (uint64_t)off;
        if (u > 0x10FFFFu || (u >= 0xD800u && u <= 0xDFFFu)) return 0;
        uni_out[0] = (uint32_t)u;
        return 1;
    }
    if ((size_t)r->val > cm->n_pool || (size_t)r->dst_len > cm->n_pool - r->val) return 0;
    const uint8_t *b = cm->pool + r->val;
    int out = 0;
    size_t i = 0;
    while (i + 1 < r->dst_len && out < max_uni) {
        uint32_t w = ((uint32_t)b[i] << 8) | b[i + 1];
        if (i + 3 < r->dst_len && w >= 0xD800u && w <= 0xDBFFu) {
            uint32_t w2 = ((uint32_t)b[i + 2] << 8) | b[i + 3];
            if (i + 4 >= r->dst_len) {
                uint64_t w2u = (uint64_t)w2 + (uint64_t)off;
                if (w2u > 0xDFFFu) return 0;
                w2 = (uint32_t)w2u;
            }
            if (w2 >= 0xDC00u && w2 <= 0xDFFFu) {
                uni_out[out++] = 0x10000u + ((w - 0xD800u) << 10) + (w2 - 0xDC00u);
                i += 4;
                continue;
            }
        }
        if (i + 2 >= r->dst_len) {
            uint64_t wu = (uint64_t)w + (uint64_t)off;
            if (wu > 0xFFFFu) return 0;
            w = (uint32_t)wu;
        }
        if (w < 0xD800u || w > 0xDFFFu) uni_out[out++] = w;
        i += 2;
    }
    return out;
}

int cmap_unicode(const CMap *cm, uint32_t cid_o_cod, uint32_t *uni_out, int max_uni) {
    if (!cm || !uni_out || max_uni <= 0) return 0;
    size_t lo = 0, hi = cm->n_bf_chars;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const CMapBfRango *e = &cm->bf_chars[mid];
        if (e->lo < cid_o_cod) lo = mid + 1;
        else if (e->lo > cid_o_cod) hi = mid;
        else return cmap_bf_resuelve(cm, e, cid_o_cod, uni_out, max_uni);
    }
    if (cm->bf_rangos_disjuntos) {
        lo = 0;
        hi = cm->n_bf_rangos;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            const CMapBfRango *r = &cm->bf_rangos[mid];
            if (r->hi < cid_o_cod) lo = mid + 1;
            else if (r->lo > cid_o_cod) hi = mid;
            else return cmap_bf_resuelve(cm, r, cid_o_cod, uni_out, max_uni);
        }
    } else {
        for (size_t i = cm->n_bf_rangos; i-- > 0;) {
            const CMapBfRango *r = &cm->bf_rangos[i];
            if (cid_o_cod >= r->lo && cid_o_cod <= r->hi)
                return cmap_bf_resuelve(cm, r, cid_o_cod, uni_out, max_uni);
        }
    }
    return 0;
}
