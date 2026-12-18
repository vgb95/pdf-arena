// Inflado DEFLATE propio (RFC 1951) con envoltorio zlib (RFC 1950) y
// decodificación en paralelo de un único stream largo.
//
// Ataca al gigapixel: 2,5 GB comprimidos en un solo stream Flate. El camino
// paralelo reparte el stream en tramos que empiezan en fronteras de bloque,
// decodifica cada tramo en su hilo con una ventana de 32 KB especulativa y cose
// los resultados: si un tramo leyó de la ventana bytes que no son los reales,
// se redecodifica en serie con la ventana buena. La versión paralela da
// exactamente el mismo resultado que la secuencial.
//
// Todo es propio: tablas de Huffman canónicas con subtablas, copias LZ77,
// adler32 y el reparto en hilos. Sin dependencias externas.

#include "inflar.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------------ adler32

#define ADLER_BASE 65521u
#define ADLER_NMAX 5552u

// Actualiza la suma de Adler con 'n' bytes.
static uint32_t adler32_bloque(uint32_t adler, const uint8_t *p, size_t n) {
    uint32_t a = adler & 0xffffu;
    uint32_t b = adler >> 16;
    while (n) {
        size_t m = n < ADLER_NMAX ? n : ADLER_NMAX;
        n -= m;
        while (m >= 16) {
            a += p[0]; b += a; a += p[1]; b += a;
            a += p[2]; b += a; a += p[3]; b += a;
            a += p[4]; b += a; a += p[5]; b += a;
            a += p[6]; b += a; a += p[7]; b += a;
            a += p[8]; b += a; a += p[9]; b += a;
            a += p[10]; b += a; a += p[11]; b += a;
            a += p[12]; b += a; a += p[13]; b += a;
            a += p[14]; b += a; a += p[15]; b += a;
            p += 16;
            m -= 16;
        }
        while (m--) {
            a += *p++;
            b += a;
        }
        a %= ADLER_BASE;
        b %= ADLER_BASE;
    }
    return (b << 16) | a;
}

// Combina las sumas de dos streams consecutivos, el segundo de 'n2' bytes.
static uint32_t adler32_combinar(uint32_t a1, uint32_t a2, uint64_t n2) {
    uint32_t rem = (uint32_t)(n2 % ADLER_BASE);
    uint32_t s1 = a1 & 0xffffu;
    uint32_t s2 = (rem * s1) % ADLER_BASE;
    s1 += (a2 & 0xffffu) + ADLER_BASE - 1;
    s2 += ((a1 >> 16) & 0xffffu) + ((a2 >> 16) & 0xffffu) + ADLER_BASE - rem;
    if (s1 >= ADLER_BASE) s1 -= ADLER_BASE;
    if (s1 >= ADLER_BASE) s1 -= ADLER_BASE;
    if (s2 >= (ADLER_BASE << 1)) s2 -= ADLER_BASE << 1;
    if (s2 >= ADLER_BASE) s2 -= ADLER_BASE;
    return (s2 << 16) | s1;
}

// ------------------------------------------------------------------ lector de bits

typedef struct {
    const uint8_t *inicio;  // primer byte del lector
    const uint8_t *p;       // siguiente byte por cargar
    const uint8_t *fin;
    uint64_t bits;          // bits pendientes; el primero en el bit 0
    int nbits;
    uint64_t bit_base;      // bit absoluto del byte 'inicio'
} Lector;

static inline void lector_init(Lector *l, const uint8_t *p, size_t n) {
    l->inicio = p;
    l->p = p;
    l->fin = p + n;
    l->bits = 0;
    l->nbits = 0;
    l->bit_base = 0;
}

// Carga bytes hasta tener al menos 'n' bits; 0 si no quedan más.
static inline int lector_asegurar(Lector *l, int n) {
    while (l->nbits < n) {
        if (l->p >= l->fin) return 0;
        l->bits |= (uint64_t)(*l->p++) << l->nbits;
        l->nbits += 8;
    }
    return 1;
}

static inline uint64_t lector_bitpos(const Lector *l) {
    return l->bit_base + (uint64_t)(l->p - l->inicio) * 8 - (uint64_t)l->nbits;
}

// Consume 'n' bits ya asegurados.
static inline void lector_saltar(Lector *l, int n) {
    l->bits >>= n;
    l->nbits -= n;
}

// Lee 'n' bits (n <= 16); -1 si el stream se acaba antes.
static inline int leer_bits(Lector *l, int n) {
    int v;
    if (n == 0) return 0;
    if (l->nbits < n && !lector_asegurar(l, n)) return -1;
    if (l->nbits < n) return -1;
    v = (int)(l->bits & ((((uint64_t)1) << n) - 1));
    lector_saltar(l, n);
    return v;
}

// Coloca el lector en el bit 'bitpos' del stream 'src' de 'n' bytes.
static void lector_en(Lector *l, const uint8_t *src, size_t n, uint64_t bitpos) {
    size_t by = (size_t)(bitpos >> 3);
    int r = (int)(bitpos & 7);
    if (by > n) by = n;
    lector_init(l, src + by, n - by);
    l->bit_base = bitpos & ~(uint64_t)7;
    if (r && lector_asegurar(l, r)) lector_saltar(l, r);
}

// ------------------------------------------------------------------ huffman

#define HUFF_RAPIDO 10
#define HUFF_ENTRADAS 16384u

typedef struct {
    uint16_t valor;  // símbolo, o índice de la subtabla
    uint8_t bits;    // bits que consume la entrada (0 = entrada inválida)
    uint8_t extra;   // bits de la subtabla (0 = hoja)
} EntradaHuff;

typedef struct {
    EntradaHuff *tabla;
    unsigned ocupadas;
} Huff;

static uint32_t invertir_bits(uint32_t v, int n) {
    uint32_t r = 0;
    while (n--) {
        r = (r << 1) | (v & 1u);
        v >>= 1;
    }
    return r;
}

// Construye una tabla canónica de un nivel con subtablas para los códigos más
// largos que HUFF_RAPIDO. 'mem' debe tener HUFF_ENTRADAS entradas.
static int huff_construir(Huff *h, EntradaHuff *mem, const uint8_t *largos, int nsimb, int max_largo) {
    int cuenta[16] = {0};
    int siguiente[16];
    int i, l, codigo;
    h->tabla = mem;
    h->ocupadas = 1u << HUFF_RAPIDO;
    memset(mem, 0, (1u << HUFF_RAPIDO) * sizeof *mem);
    if (max_largo > 15) return -1;
    for (i = 0; i < nsimb; i++) {
        l = largos[i];
        if (l > max_largo) return -1;
        if (l) cuenta[l]++;
    }
    {
        long resto = 1;  // Kraft: ningún código de más
        for (l = 1; l <= max_largo; l++) {
            resto <<= 1;
            resto -= cuenta[l];
            if (resto < 0) return -1;
        }
    }
    codigo = 0;
    for (l = 1; l <= max_largo; l++) {
        codigo = (codigo + cuenta[l - 1]) << 1;
        siguiente[l] = codigo;
    }
    for (i = 0; i < nsimb; i++) {
        uint32_t rev;
        l = largos[i];
        if (!l) continue;
        rev = invertir_bits((uint32_t)siguiente[l]++, l);
        if (l <= HUFF_RAPIDO) {
            uint32_t j;
            for (j = rev; j < (1u << HUFF_RAPIDO); j += 1u << l)
                mem[j] = (EntradaHuff){(uint16_t)i, (uint8_t)l, 0};
        } else {
            uint32_t pref = rev & ((1u << HUFF_RAPIDO) - 1);
            uint32_t resto = rev >> HUFF_RAPIDO;
            int extra = max_largo - HUFF_RAPIDO;
            EntradaHuff *raiz = &mem[pref];
            uint32_t j;
            if (raiz->bits == 0) {
                if (h->ocupadas + ((unsigned)1 << extra) > HUFF_ENTRADAS) return -1;
                raiz->valor = (uint16_t)h->ocupadas;
                raiz->bits = HUFF_RAPIDO;
                raiz->extra = (uint8_t)extra;
                memset(mem + h->ocupadas, 0, ((size_t)1 << extra) * sizeof *mem);
                h->ocupadas += 1u << extra;
            } else if (raiz->extra == 0) {
                return -1;  // un código corto no puede ser prefijo de uno largo
            }
            for (j = resto; j < (1u << extra); j += 1u << (l - HUFF_RAPIDO))
                mem[raiz->valor + j] = (EntradaHuff){(uint16_t)i, (uint8_t)(l - HUFF_RAPIDO), 0};
        }
    }
    return 0;
}

// Decodifica un símbolo; 0 si va bien, -1 si el código no existe o faltan bits.
static inline int huff_simbolo(const Huff *h, Lector *l, int *sim) {
    EntradaHuff e, s;
    uint32_t v, w;
    lector_asegurar(l, HUFF_RAPIDO);
    v = (uint32_t)(l->bits & ((1u << HUFF_RAPIDO) - 1));
    e = h->tabla[v];
    if (e.bits == 0) return -1;
    if (e.extra == 0) {
        if (l->nbits < e.bits) return -1;
        lector_saltar(l, e.bits);
        *sim = e.valor;
        return 0;
    }
    if (l->nbits < HUFF_RAPIDO) return -1;
    lector_saltar(l, HUFF_RAPIDO);
    lector_asegurar(l, e.extra);
    w = (uint32_t)(l->bits & ((1u << e.extra) - 1));
    s = h->tabla[e.valor + w];
    if (s.bits == 0 || l->nbits < s.bits) return -1;
    lector_saltar(l, s.bits);
    *sim = s.valor;
    return 0;
}

// ------------------------------------------------------------------ tablas de DEFLATE

static const uint16_t LARGO_BASE[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
};

static const uint8_t LARGO_EXTRA[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
};

static const uint16_t DIST_BASE[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
};

static const uint8_t DIST_EXTRA[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
};

// ------------------------------------------------------------------ salida

typedef struct {
    uint8_t *dst;          // destino lineal (modo normal)
    uint64_t base;         // posición global del primer byte del tramo
    uint64_t limite;       // capacidad global
    uint64_t pos;          // bytes producidos en el tramo
    const uint8_t *previa;  // ventana de 32 KB anterior al tramo
    int ventana;           // 1 si 'previa' tiene los 32 KB completos
    uint8_t *anillo;       // [ventana 32 KB][trabajo] en el pase de longitudes
    size_t anillo_cap;
    size_t anillo_usado;
} Salida;

// Reserva 'n' bytes contiguos de salida; NULL si no caben.
static uint8_t *reservar(Salida *s, size_t n) {
    if (s->anillo) {
        if (n > s->anillo_cap || s->pos + n > s->limite) return NULL;
        if (s->anillo_usado + n > s->anillo_cap) {
            // conservar los últimos 32 KB delante del área de trabajo
            memmove(s->anillo, s->anillo + s->anillo_usado, 32768);
            s->anillo_usado = 0;
        }
        return s->anillo + 32768 + s->anillo_usado;
    }
    if (s->base + s->pos + n > s->limite) return NULL;
    return s->dst + s->base + s->pos;
}

static inline void confirmar(Salida *s, size_t n) {
    s->pos += n;
    if (s->anillo) s->anillo_usado += n;
}

// Copia una repetición LZ77: 'largo' bytes tomados de 'dist' posiciones atrás.
// 'd' es el destino y ya tiene 'dist' bytes válidos delante (en el propio
// buffer o en la ventana 'previa').
static inline void copiar_match(Salida *s, uint8_t *d, unsigned dist, unsigned largo) {
    if (s->anillo || dist <= s->pos) {
        // fuente contigua en el mismo buffer
        if (dist >= largo) {
            memcpy(d, d - dist, largo);
        } else if (dist == 1) {
            memset(d, d[-1], largo);
        } else {
            unsigned hecho = 0;
            while (hecho < largo) {
                unsigned m = largo - hecho;
                if (m > dist) m = dist;
                memcpy(d + hecho, d + hecho - dist, m);
                hecho += m;
            }
        }
        return;
    }
    // Cruza el inicio del tramo: los primeros bytes están en la ventana.
    {
        unsigned i;
        for (i = 0; i < largo; i++) {
            int64_t f = (int64_t)s->pos + (int64_t)i - (int64_t)dist;
            if (f < 0) d[i] = s->previa[32768 + f];
            else d[i] = d[(ptrdiff_t)i - (ptrdiff_t)dist];
        }
    }
}

// ------------------------------------------------------------------ decodificador

typedef struct {
    uint32_t pos;    // posición del byte de salida afectado
    uint16_t dist;
    uint16_t largo;
} Marcador;

typedef struct {
    Salida s;
    Huff lit, dist, cl;
    EntradaHuff mem_lit[HUFF_ENTRADAS];
    EntradaHuff mem_dist[HUFF_ENTRADAS];
    EntradaHuff mem_cl[1u << HUFF_RAPIDO];
    int fijos;
    Marcador *marcas;
    size_t nmarcas;
    size_t capmarcas;
    int marcas_llenas;
} Decod;

static void huff_fijos(Decod *d) {
    uint8_t largos[288];
    int i;
    if (d->fijos) return;
    for (i = 0; i < 144; i++) largos[i] = 8;
    for (; i < 256; i++) largos[i] = 9;
    for (; i < 280; i++) largos[i] = 7;
    for (; i < 288; i++) largos[i] = 8;
    (void)huff_construir(&d->lit, d->mem_lit, largos, 288, 15);
    for (i = 0; i < 30; i++) largos[i] = 5;
    (void)huff_construir(&d->dist, d->mem_dist, largos, 30, 15);
    d->fijos = 1;
}

// Cabecera de un bloque dinámico: tabla de longitudes y tablas de símbolos.
static int bloque_dinamico(Decod *d, Lector *l) {
    static const uint8_t orden[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint8_t largos_cl[19] = {0};
    uint8_t largos[286 + 30];
    int hlit, hdist, hclen, i, total;
    d->fijos = 0;  // las tablas fijas ya no valen
    hlit = leer_bits(l, 5);
    hdist = leer_bits(l, 5);
    hclen = leer_bits(l, 4);
    if (hlit < 0 || hdist < 0 || hclen < 0) return -1;
    hlit += 257;
    hdist += 1;
    hclen += 4;
    if (hlit > 286 || hdist > 30) return -1;
    for (i = 0; i < hclen; i++) {
        int v = leer_bits(l, 3);
        if (v < 0) return -1;
        largos_cl[orden[i]] = (uint8_t)v;
    }
    if (huff_construir(&d->cl, d->mem_cl, largos_cl, 19, 7)) return -1;
    total = hlit + hdist;
    i = 0;
    while (i < total) {
        int sim, rep, extra;
        uint8_t v;
        if (huff_simbolo(&d->cl, l, &sim)) return -1;
        if (sim < 16) {
            largos[i++] = (uint8_t)sim;
            continue;
        }
        if (sim == 16) {
            if (i == 0) return -1;
            v = largos[i - 1];
            extra = leer_bits(l, 2);
            rep = extra < 0 ? -1 : 3 + extra;
        } else if (sim == 17) {
            v = 0;
            extra = leer_bits(l, 3);
            rep = extra < 0 ? -1 : 3 + extra;
        } else {
            v = 0;
            extra = leer_bits(l, 7);
            rep = extra < 0 ? -1 : 11 + extra;
        }
        if (rep < 0 || i + rep > total) return -1;
        while (rep--) largos[i++] = v;
    }
    if (largos[256] == 0) return -1;  // sin fin de bloque
    if (huff_construir(&d->lit, d->mem_lit, largos, hlit, 15)) return -1;
    if (huff_construir(&d->dist, d->mem_dist, largos + hlit, hdist, 15)) return -1;
    return 0;
}

// Copia 'n' bytes del stream a la salida (tras alinear a byte).
static int emitir(Lector *l, Salida *s, size_t n) {
    while (n) {
        size_t m = n;
        size_t hecho = 0;
        uint8_t *d;
        if (m > ((size_t)1 << 16)) m = (size_t)1 << 16;
        d = reservar(s, m);
        if (!d) return -1;
        while (hecho < m && l->nbits >= 8) {
            d[hecho++] = (uint8_t)l->bits;
            l->bits >>= 8;
            l->nbits -= 8;
        }
        if (hecho < m) {
            size_t disp = (size_t)(l->fin - l->p);
            size_t k = m - hecho;
            if (k > disp) k = disp;
            if (k) {
                memcpy(d + hecho, l->p, k);
                l->p += k;
                hecho += k;
            }
        }
        if (hecho < m) return -1;
        confirmar(s, m);
        n -= m;
    }
    return 0;
}

// Bloque almacenado: LEN/NLEN y los bytes tal cual.
static int bloque_almacenado(Decod *d, Lector *l) {
    int resto = l->nbits & 7;
    int len, nlen;
    l->bits >>= resto;
    l->nbits -= resto;
    len = leer_bits(l, 16);
    nlen = leer_bits(l, 16);
    if (len < 0 || nlen < 0) return -1;
    if (((len ^ 0xffff) & 0xffff) != nlen) return -1;
    return emitir(l, &d->s, (size_t)len);
}

// Símbolos de un bloque (literales y repeticiones) hasta el fin de bloque.
static int bloque_datos(Decod *d, Lector *l) {
    Salida *s = &d->s;
    for (;;) {
        int sim;
        if (huff_simbolo(&d->lit, l, &sim)) return -1;
        if (sim < 256) {
            uint8_t *p = reservar(s, 1);
            if (!p) return -1;
            *p = (uint8_t)sim;
            confirmar(s, 1);
        } else if (sim == 256) {
            return 0;
        } else {
            unsigned largo, dist;
            int ex, ds, v;
            uint8_t *p;
            if (sim > 285) return -1;
            largo = LARGO_BASE[sim - 257];
            ex = LARGO_EXTRA[sim - 257];
            if (ex) {
                v = leer_bits(l, ex);
                if (v < 0) return -1;
                largo += (unsigned)v;
            }
            if (huff_simbolo(&d->dist, l, &ds)) return -1;
            if (ds > 29) return -1;
            dist = DIST_BASE[ds];
            ex = DIST_EXTRA[ds];
            if (ex) {
                v = leer_bits(l, ex);
                if (v < 0) return -1;
                dist += (unsigned)v;
            }
            if ((uint64_t)dist > s->pos + (s->ventana ? 32768u : 0u)) return -1;
            p = reservar(s, largo);
            if (!p) return -1;
            if (d->marcas && (uint64_t)dist > s->pos) {
                if (d->nmarcas < d->capmarcas)
                    d->marcas[d->nmarcas++] = (Marcador){(uint32_t)s->pos, (uint16_t)dist, (uint16_t)largo};
                else
                    d->marcas_llenas = 1;
            }
            copiar_match(s, p, dist, largo);
            confirmar(s, largo);
        }
    }
}

// Decodifica bloques desde la posición actual.
// 'fin_bits' != 0: parar al empezar un bloque justo en ese bit.
// 'hasta_final': parar tras el bloque con BFINAL.
static int decodificar(Decod *d, Lector *l, uint64_t fin_bits, int hasta_final, int *final_visto) {
    for (;;) {
        uint64_t bp = lector_bitpos(l);
        int bfinal, btype;
        if (fin_bits && bp >= fin_bits) return bp == fin_bits ? 0 : -1;
        bfinal = leer_bits(l, 1);
        btype = leer_bits(l, 2);
        if (bfinal < 0 || btype < 0) return -1;
        if (btype == 0) {
            if (bloque_almacenado(d, l)) return -1;
        } else if (btype == 1) {
            huff_fijos(d);
            if (bloque_datos(d, l)) return -1;
        } else if (btype == 2) {
            if (bloque_dinamico(d, l)) return -1;
            if (bloque_datos(d, l)) return -1;
        } else {
            return -1;
        }
        if (bfinal) {
            if (final_visto) *final_visto = 1;
            if (hasta_final) return 0;
        }
    }
}

// ------------------------------------------------------------------ camino secuencial

// Decodifica el stream DEFLATE entero; deja en 'fin_bits' dónde acaba.
static ptrdiff_t serie(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, uint64_t *fin_bits) {
    Lector l;
    Decod d;
    int final = 0;
    memset(&d, 0, sizeof d);
    d.s.dst = dst;
    d.s.limite = cap;
    lector_init(&l, src, n);
    if (decodificar(&d, &l, 0, 1, &final)) return -1;
    if (fin_bits) *fin_bits = lector_bitpos(&l);
    return (ptrdiff_t)d.s.pos;
}

// Cabecera zlib (RFC 1950): método, ventana, FCHECK y FDICT.
static int cabecera_zlib(const uint8_t **psrc, size_t *pn) {
    unsigned cmf, flg;
    if (*pn < 2) return -1;
    cmf = (*psrc)[0];
    flg = (*psrc)[1];
    if ((cmf & 15u) != 8u || (cmf >> 4) > 7u) return -1;
    if (((cmf << 8) | flg) % 31u) return -1;
    if (flg & 32u) return -1;  // diccionario previo: no soportado
    *psrc += 2;
    *pn -= 2;
    return 0;
}

ptrdiff_t inflar(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, int crudo) {
    const uint8_t *p = src;
    size_t m = n;
    uint64_t fin_bits = 0;
    ptrdiff_t r;
    if (!crudo && cabecera_zlib(&p, &m)) return -1;
    r = serie(p, m, dst, cap, &fin_bits);
    if (r < 0) return -1;
    if (!crudo) {
        size_t by = (size_t)((fin_bits + 7) / 8);
        uint32_t esperado, real;
        if (by + 4 > m) return -1;
        esperado = ((uint32_t)p[by] << 24) | ((uint32_t)p[by + 1] << 16) |
                   ((uint32_t)p[by + 2] << 8) | p[by + 3];
        real = adler32_bloque(1, dst, (size_t)r);
        if (esperado != real) return -1;
    }
    return r;
}

// ------------------------------------------------------------------ camino paralelo

#define ANILLO_CAP (((size_t)1) << 18)
#define MARGEN_BITS (((uint64_t)1) << 19)       // 64 KB alrededor del objetivo
#define SEPARACION_MIN (((uint64_t)8) * 4096)   // 4 KB entre fronteras
#define MAX_TRAMOS 64
#define MAX_MARCAS 32768

typedef struct {
    const uint8_t *src;
    size_t n;
    uint8_t *dst;
    size_t cap;
    uint64_t inicio_bits;
    uint64_t fin_bits;  // 0 en el último tramo
    int ultimo;
    int crudo;
    int fase;           // 1: longitudes y colas; 2: escritura con ventana
    int fallo;
    uint64_t largo;
    uint64_t largo1;
    uint64_t base;
    uint8_t cola[32768];
    const uint8_t *ventana;
    Marcador *marcas;
    size_t nmarcas;
    int marcas_llenas;
    uint32_t adler;
    uint32_t adler_esperado;
} Tramo;

// Decodifica un tramo completo; 0 si va bien.
static int decodificar_tramo(Tramo *t) {
    Decod *d = calloc(1, sizeof *d);
    uint8_t *anillo = NULL;
    Lector l;
    int final = 0;
    int r;
    if (!d) return -1;
    lector_en(&l, t->src, t->n, t->inicio_bits);
    d->s.limite = t->cap;
    if (t->fase == 1) {
        anillo = malloc(32768 + ANILLO_CAP);
        if (!anillo) {
            free(d);
            return -1;
        }
        memset(anillo, 0, 32768);
        d->s.anillo = anillo;
        d->s.anillo_cap = ANILLO_CAP;
        d->s.ventana = t->inicio_bits ? 1 : 0;
    } else {
        d->s.dst = t->dst;
        d->s.base = t->base;
        d->s.previa = t->ventana;
        d->s.ventana = t->base ? 1 : 0;
        d->marcas = t->marcas;
        d->capmarcas = t->marcas ? MAX_MARCAS : 0;
    }
    r = decodificar(d, &l, t->fin_bits, t->ultimo, &final);
    if (r == 0 && t->ultimo && !final) r = -1;
    if (r == 0) {
        t->largo = d->s.pos;
        if (t->fase == 1) {
            if (t->largo >= 32768) {
                memcpy(t->cola, anillo + d->s.anillo_usado, 32768);
            } else if (!t->ultimo) {
                r = -1;  // sin material para la ventana del tramo siguiente
            }
            if (r == 0 && t->ultimo) {
                uint64_t fb = lector_bitpos(&l);
                size_t by = (size_t)((fb + 7) / 8);
                if (t->crudo) {
                    if (by != t->n) r = -1;
                } else if (by + 4 > t->n) {
                    r = -1;
                } else {
                    t->adler_esperado = ((uint32_t)t->src[by] << 24) | ((uint32_t)t->src[by + 1] << 16) |
                                        ((uint32_t)t->src[by + 2] << 8) | t->src[by + 3];
                }
            }
        } else {
            t->adler = adler32_bloque(1, t->dst + t->base, (size_t)t->largo);
            t->nmarcas = d->nmarcas;
            t->marcas_llenas = d->marcas_llenas;
        }
    }
    free(anillo);
    free(d);
    return r;
}

static void *trabajo_tramo(void *arg) {
    Tramo *t = arg;
    if (decodificar_tramo(t)) t->fallo = 1;
    return NULL;
}

// Lanza un hilo por tramo y los espera; 0 si todos arrancaron.
static int lanzar_y_esperar(Tramo *tramos, pthread_t *ids, size_t nt) {
    size_t k, lanzados = 0;
    for (k = 0; k < nt; k++) {
        if (pthread_create(&ids[k], NULL, trabajo_tramo, &tramos[k])) break;
        lanzados++;
    }
    for (k = 0; k < lanzados; k++) pthread_join(ids[k], NULL);
    return lanzados == nt ? 0 : -1;
}

// Redecodifica un tramo en serie con la ventana verdadera, sin marcadores.
static int redecodificar_tramo(Tramo *t) {
    Marcador *m = t->marcas;
    int r;
    t->marcas = NULL;
    r = decodificar_tramo(t);
    t->marcas = m;
    return r;
}

// Comprueba si en el bit 'bitpos' empieza un bloque. Los almacenados y los
// dinámicos se validan por su cabecera; los fijos, solo con 'profundo'
// (decodificando el bloque entero). Tras un almacenado se comprueba también
// el bloque siguiente.
static int validar_en(const uint8_t *src, size_t n, uint64_t bitpos, int profundo, Decod *rascunho) {
    int vueltas = 0;
    for (;;) {
        size_t by = (size_t)(bitpos >> 3);
        int r = (int)(bitpos & 7);
        uint32_t v;
        int tipo;
        Lector l;
        if (by + 4 > n) return 0;
        v = (uint32_t)src[by] | ((uint32_t)src[by + 1] << 8) |
            ((uint32_t)src[by + 2] << 16) | ((uint32_t)src[by + 3] << 24);
        tipo = (int)((v >> (r + 1)) & 3u);
        if (tipo == 3) return 0;
        if (tipo == 1 && !profundo) return 0;
        lector_en(&l, src, n, bitpos);
        if (leer_bits(&l, 1) < 0 || leer_bits(&l, 2) < 0) return 0;
        if (tipo == 0) {
            int resto = l.nbits & 7;
            int len, nlen;
            uint64_t fin;
            l.bits >>= resto;
            l.nbits -= resto;
            len = leer_bits(&l, 16);
            nlen = leer_bits(&l, 16);
            if (len < 0 || nlen < 0 || ((len ^ 0xffff) & 0xffff) != nlen) return 0;
            fin = lector_bitpos(&l) + (uint64_t)len * 8;
            if (fin > (uint64_t)n * 8) return 0;
            if (fin == (uint64_t)n * 8 || ++vueltas >= 8) return 1;
            bitpos = fin;
            continue;
        }
        if (tipo == 2) {
            // Filtro barato: tamaños en rango y tabla de longitudes completa.
            Lector lc = l;
            int hlit = leer_bits(&lc, 5), hdist = leer_bits(&lc, 5), hclen = leer_bits(&lc, 4);
            long resto = 1;
            int i;
            if (hlit < 0 || hdist < 0 || hclen < 0) return 0;
            if (hlit + 257 > 286 || hdist + 1 > 30) return 0;
            hclen += 4;
            {
                int cuenta[16] = {0};
                for (i = 0; i < hclen; i++) {
                    int x = leer_bits(&lc, 3);
                    if (x < 0) return 0;
                    cuenta[x]++;
                }
                for (i = 1; i <= 7; i++) {
                    resto <<= 1;
                    resto -= cuenta[i];
                    if (resto < 0) return 0;
                }
            }
            if (resto != 0) return 0;
            if (bloque_dinamico(rascunho, &l)) return 0;
        } else {
            huff_fijos(rascunho);
        }
        if (!profundo) return 1;
        {
            uint8_t anillo[32768 + 65536];
            uint64_t fin;
            int ok;
            memset(anillo, 0, 32768);
            rascunho->s.anillo = anillo;
            rascunho->s.anillo_cap = 65536;
            rascunho->s.anillo_usado = 0;
            rascunho->s.pos = 0;
            rascunho->s.limite = ((uint64_t)1) << 20;
            rascunho->s.ventana = 1;
            ok = bloque_datos(rascunho, &l) == 0;
            rascunho->s.anillo = NULL;
            if (!ok) return 0;
            fin = lector_bitpos(&l);
            if (fin == (uint64_t)n * 8) return 1;
            return validar_en(src, n, fin, 0, rascunho);
        }
    }
}

// Busca una frontera de bloque en bits cerca de 'objetivo', sin bajar de
// 'minimo'. Prefiere almacenados y dinámicos; los fijos, solo si no hay otros.
static int buscar_frontera(const uint8_t *src, size_t n, uint64_t minimo, uint64_t objetivo,
                           uint64_t *hallada, Decod *rascunho) {
    uint64_t tope = (uint64_t)n * 8;
    uint64_t fin, b;
    if (objetivo > tope) objetivo = tope;
    fin = objetivo + MARGEN_BITS;
    if (fin > tope) fin = tope;
    for (b = objetivo; b < fin; b++)
        if (validar_en(src, n, b, 0, rascunho)) {
            *hallada = b;
            return 1;
        }
    for (b = objetivo; b-- > minimo;)
        if (validar_en(src, n, b, 0, rascunho)) {
            *hallada = b;
            return 1;
        }
    for (b = objetivo; b < fin; b++)
        if (validar_en(src, n, b, 1, rascunho)) {
            *hallada = b;
            return 1;
        }
    for (b = objetivo; b-- > minimo;)
        if (validar_en(src, n, b, 1, rascunho)) {
            *hallada = b;
            return 1;
        }
    return 0;
}

ptrdiff_t inflar_paralelo(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, int crudo, int hilos) {
    const uint8_t *p = src;
    size_t m = n;
    size_t hilos_ef, objetivo, nt = 0, k;
    uint64_t *fronteras = NULL;
    Tramo *tramos = NULL;
    pthread_t *ids = NULL;
    Decod *rascunho = NULL;
    uint32_t adler = 1;
    uint64_t total = 0;
    ptrdiff_t r = -1;

    if (!crudo && cabecera_zlib(&p, &m)) return -1;
    if (hilos <= 1 || m < (((size_t)4) << 20) || cap == 0) return inflar(src, n, dst, cap, crudo);

    hilos_ef = (size_t)hilos;
    objetivo = m / (hilos_ef * 2);
    if (objetivo < (((size_t)1) << 20)) objetivo = ((size_t)1) << 20;
    nt = (m + objetivo - 1) / objetivo;
    if (nt < 2) nt = 2;
    if (nt > MAX_TRAMOS) nt = MAX_TRAMOS;

    fronteras = calloc(nt, sizeof *fronteras);
    tramos = calloc(nt, sizeof *tramos);
    ids = calloc(nt, sizeof *ids);
    rascunho = calloc(1, sizeof *rascunho);
    if (!fronteras || !tramos || !ids || !rascunho) goto salir;

    for (k = 1; k < nt; k++) {
        uint64_t objetivo_bits = ((uint64_t)m * 8) * k / nt;
        uint64_t minimo = fronteras[k - 1] + SEPARACION_MIN;
        uint64_t hallada = 0;
        if (minimo >= (uint64_t)m * 8) break;
        if (objetivo_bits < minimo) objetivo_bits = minimo;
        if (!buscar_frontera(p, m, minimo, objetivo_bits, &hallada, rascunho)) break;
        fronteras[k] = hallada;
    }
    nt = k;
    if (nt < 2) goto salir;

    for (k = 0; k < nt; k++) {
        Tramo *t = &tramos[k];
        t->src = p;
        t->n = m;
        t->dst = dst;
        t->cap = cap;
        t->inicio_bits = fronteras[k];
        t->fin_bits = (k + 1 < nt) ? fronteras[k + 1] : 0;
        t->ultimo = (k + 1 == nt);
        t->crudo = crudo;
        t->fase = 1;
    }
    if (lanzar_y_esperar(tramos, ids, nt)) goto salir;
    for (k = 0; k < nt; k++)
        if (tramos[k].fallo) goto salir;
    for (k = 0; k + 1 < nt; k++)
        if (tramos[k].largo < 32768) goto salir;

    {
        uint64_t base = 0;
        for (k = 0; k < nt; k++) {
            tramos[k].base = base;
            tramos[k].largo1 = tramos[k].largo;
            if (base > cap || tramos[k].largo > cap - base) goto salir;
            base += tramos[k].largo;
        }
        total = base;
    }

    for (k = 0; k < nt; k++) {
        Tramo *t = &tramos[k];
        t->fase = 2;
        t->fallo = 0;
        t->nmarcas = 0;
        t->marcas_llenas = 0;
        // ventana especulativa: la cola que dio el primer pase del tramo anterior
        t->ventana = k ? tramos[k - 1].cola : NULL;
        if (k) {
            t->marcas = malloc(MAX_MARCAS * sizeof *t->marcas);
            if (!t->marcas) goto salir;
        }
    }
    if (lanzar_y_esperar(tramos, ids, nt)) goto salir;
    for (k = 0; k < nt; k++)
        if (tramos[k].fallo || tramos[k].largo != tramos[k].largo1) goto salir;

    // Coser: cada tramo solo es fiable si su ventana especulativa coincidía
    // con la verdadera en todos los bytes que leyeron sus copias externas.
    for (k = 1; k < nt; k++) {
        Tramo *t = &tramos[k];
        const uint8_t *verdadera = dst + t->base - 32768;
        int igual = 1;
        if (t->marcas_llenas) {
            igual = memcmp(t->ventana, verdadera, 32768) == 0;
        } else {
            size_t j;
            for (j = 0; j < t->nmarcas && igual; j++) {
                Marcador mm = t->marcas[j];
                unsigned i;
                for (i = 0; i < (unsigned)mm.largo; i++) {
                    int64_t f = (int64_t)mm.pos + (int64_t)i - (int64_t)mm.dist;
                    if (f < 0 && t->ventana[32768 + f] != verdadera[32768 + f]) {
                        igual = 0;
                        break;
                    }
                }
            }
        }
        if (!igual) {
            t->ventana = verdadera;
            if (redecodificar_tramo(t) || t->largo != t->largo1) goto salir;
        }
    }

    for (k = 0; k < nt; k++) {
        adler = adler32_combinar(adler, tramos[k].adler, tramos[k].largo);
    }
    if (!crudo && adler != tramos[nt - 1].adler_esperado) goto salir;
    r = (ptrdiff_t)total;

salir:
    if (tramos) {
        size_t j;
        for (j = 0; j < nt; j++) free(tramos[j].marcas);
    }
    free(tramos);
    free(fronteras);
    free(ids);
    free(rascunho);
    if (r < 0) return inflar(src, n, dst, cap, crudo);
    return r;
}
