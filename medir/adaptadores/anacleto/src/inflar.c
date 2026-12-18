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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// NEON en ARM (obligatorio en aarch64); fuera de ARM no se compila nada de esto.
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define ANACLETO_NEON 1
#endif

// ------------------------------------------------------------------ adler32

#define ADLER_BASE 65521u
#define ADLER_NMAX 5552u

#ifdef ANACLETO_NEON
// Suma horizontal de los cuatro lanes de 32 bits.
static inline uint32_t suma_u32x4(uint32x4_t v) {
    return vgetq_lane_u32(v, 0) + vgetq_lane_u32(v, 1) + vgetq_lane_u32(v, 2) +
           vgetq_lane_u32(v, 3);
}
#endif

// Actualiza la suma de Adler con 'n' bytes.
static uint32_t adler32_bloque(uint32_t adler, const uint8_t *p, size_t n) {
    uint32_t a = adler & 0xffffu;
    uint32_t b = adler >> 16;
    while (n) {
        size_t m = n < ADLER_NMAX ? n : ADLER_NMAX;
        n -= m;
#ifdef ANACLETO_NEON
        {
            // 16 bytes por vuelta con cuatro acumuladores de 32 bits:
            // s1a/s1b suman los bytes, s2 acumula las 'a' parciales (para la
            // 'b') y w acumula los pesos 16..1 de dentro de cada vuelta.
            // Al final: a = a0 + Σbytes y
            // b = b0 + 16·vueltas·a0 + 16·Σ(a_parcial - a0) + Σpeso·byte.
            static const uint8_t pesos[16] = {16, 15, 14, 13, 12, 11, 10, 9,
                                             8, 7, 6, 5, 4, 3, 2, 1};
            const uint8x16_t vpesos = vld1q_u8(pesos);
            uint32x4_t s1a = vdupq_n_u32(0), s1b = vdupq_n_u32(0);
            uint32x4_t s2 = vdupq_n_u32(0), w = vdupq_n_u32(0);
            size_t vueltas = m >> 4;
            size_t k;
            for (k = 0; k < vueltas; k++) {
                uint8x16_t v = vld1q_u8(p + 16 * k);
                s2 = vaddq_u32(s2, s1a);
                s2 = vaddq_u32(s2, s1b);
                w = vpadalq_u16(w, vmull_u8(vget_low_u8(v), vget_low_u8(vpesos)));
                w = vpadalq_u16(w, vmull_u8(vget_high_u8(v), vget_high_u8(vpesos)));
                s1a = vpadalq_u16(s1a, vmovl_u8(vget_low_u8(v)));
                s1b = vpadalq_u16(s1b, vmovl_u8(vget_high_u8(v)));
            }
            if (vueltas) {
                uint64_t bb = (uint64_t)b + 16u * (uint64_t)vueltas * a +
                              16u * (uint64_t)suma_u32x4(s2) + suma_u32x4(w);
                a += suma_u32x4(s1a) + suma_u32x4(s1b);
                b = (uint32_t)(bb % ADLER_BASE);
                a %= ADLER_BASE;
                p += vueltas * 16;
                m &= 15;
            }
        }
#endif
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

// Carga 8 bytes como entero little-endian, el orden de los bits del stream.
static inline uint64_t cargar64_le(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint64_t w;
    memcpy(&w, p, 8);
    return w;
#else
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
#endif
}

// Carga bytes hasta tener al menos 'n' bits; 0 si no quedan más.
static inline int lector_asegurar(Lector *l, int n) {
    if (l->nbits >= n) return 1;
    if (l->nbits <= 56 && (size_t)(l->fin - l->p) >= 8) {
        // Camino rápido: 8 bytes de golpe. Solo caben (64 - nbits) / 8 bytes
        // enteros; los bits que no caben se descartan y se releerán después
        // (valen lo mismo que lo que se va a releer, así que el OR es exacto).
        unsigned k = (unsigned)(64 - l->nbits) >> 3;
        l->bits |= cargar64_le(l->p) << l->nbits;
        l->p += k;
        l->nbits += (int)(k * 8);
        if (l->nbits >= n) return 1;
    }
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
    uint8_t *anillo;       // [ventana 32 KB][trabajo] en el pase de longitudes / flujo
    size_t anillo_cap;
    size_t anillo_usado;
    void (*consumir)(void *ctx, const uint8_t *buf, size_t n, uint64_t abs_pos);
    void *consumir_ctx;
} Salida;

// Reserva 'n' bytes contiguos de salida; NULL si no caben.
static uint8_t *reservar(Salida *s, size_t n) {
    if (s->anillo) {
        if (n > s->anillo_cap || s->pos + n > s->limite) return NULL;
        if (s->anillo_usado + n > s->anillo_cap) {
            if (s->consumir && s->anillo_usado) {
                s->consumir(s->consumir_ctx, s->anillo + 32768, s->anillo_usado,
                            s->base + s->pos - s->anillo_usado);
            }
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
// buffer o en la ventana 'previa'); 'pos' es la posición de 'd' en el tramo.
static inline void copiar_match(Salida *s, uint8_t *d, unsigned dist, unsigned largo, uint64_t pos) {
    if (s->anillo || dist <= pos) {
        // fuente contigua en el mismo buffer
        if (dist >= largo) {
            memcpy(d, d - dist, largo);
        } else if (dist == 1) {
            memset(d, d[-1], largo);
        } else if (dist == 2 || dist == 4 || dist == 8) {
            // duplicación geométrica: dist, 2·dist, 4·dist... sin escribir de más
            unsigned hecho = dist;
            memcpy(d, d - dist, hecho);
            while (hecho < largo) {
                unsigned m = hecho < largo - hecho ? hecho : largo - hecho;
                memcpy(d + hecho, d, m);
                hecho += m;
            }
        } else if (dist > 8) {
            // de 8 en 8: dos accesos por vuelta (una carga y un almacén)
            while (largo >= 8) {
                uint64_t w;
                memcpy(&w, d - dist, 8);
                memcpy(d, &w, 8);
                d += 8;
                largo -= 8;
            }
            if (largo) memcpy(d, d - dist, largo);
        } else {
            // dist 3, 5, 6 y 7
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
            int64_t f = (int64_t)pos + (int64_t)i - (int64_t)dist;
            if (f < 0) d[i] = s->previa[32768 + f];
            else d[i] = d[(ptrdiff_t)i - (ptrdiff_t)dist];
        }
    }
}

// ------------------------------------------------------------------ decodificador

typedef struct {
    uint64_t pos;    // posición del byte de salida afectado (un tramo puede pasar de 4 GB)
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
                // 'p' ha avanzado sin consumir bits: lo que hubiera por encima
                // de nbits ya no es el lookahead del lector y se tira. Los
                // nbits bajos sí son válidos (y aquí nbits < 8).
                l->bits &= (((uint64_t)1) << l->nbits) - 1;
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

// Estado de la salida durante un bloque: copia local de Salida para no tocar
// memoria en cada símbolo (pos, hueco y anillo viven en registros). Se vuelca
// al terminar el bloque.
typedef struct {
    Salida *s;
    uint8_t *out;   // siguiente byte libre
    uint8_t *fin;   // fin del hueco contiguo
    uint64_t pos;   // bytes producidos en el tramo
} Emisor;

static inline void emisor_inicia(Emisor *e, Salida *s) {
    e->s = s;
    e->pos = s->pos;
    if (s->anillo) {
        e->out = s->anillo + 32768 + s->anillo_usado;
        e->fin = s->anillo + 32768 + s->anillo_cap;
    } else {
        e->out = s->dst + s->base + s->pos;
        e->fin = s->dst + s->limite;
    }
}

static inline void emisor_vuelca(Emisor *e) {
    e->s->pos = e->pos;
    if (e->s->anillo) e->s->anillo_usado = (size_t)(e->out - (e->s->anillo + 32768));
}

// Reserva 'n' bytes contiguos; NULL si no caben.
static inline uint8_t *emisor_reserva(Emisor *e, size_t n) {
    Salida *s = e->s;
    if (s->anillo) {
        if (n > s->anillo_cap || n > s->limite - e->pos) return NULL;
        if (n > (size_t)(e->fin - e->out)) {
            size_t usado = (size_t)(e->out - (s->anillo + 32768));
            if (s->consumir && usado)
                s->consumir(s->consumir_ctx, s->anillo + 32768, usado,
                            s->base + e->pos - usado);
            // conservar los últimos 32 KB delante del área de trabajo
            memmove(s->anillo, e->out - 32768, 32768);
            e->out = s->anillo + 32768;
        }
        return e->out;
    }
    if (n > (size_t)(e->fin - e->out)) return NULL;
    return e->out;
}

static inline void emisor_confirma(Emisor *e, size_t n) {
    e->out += n;
    e->pos += n;
}

// Símbolos de un bloque (literales y repeticiones) hasta el fin de bloque.
static int bloque_datos(Decod *d, Lector *l) {
    Salida *s = &d->s;
    Emisor e;
    int r = 0;
    emisor_inicia(&e, s);
    for (;;) {
        int sim;
        if (huff_simbolo(&d->lit, l, &sim)) { r = -1; break; }
        if (sim < 256) {
            uint8_t *p = emisor_reserva(&e, 1);
            if (!p) { r = -1; break; }
            *p = (uint8_t)sim;
            emisor_confirma(&e, 1);
        } else if (sim == 256) {
            break;
        } else {
            unsigned largo, dist;
            int ex, ds, v;
            uint8_t *p;
            if (sim > 285) { r = -1; break; }
            largo = LARGO_BASE[sim - 257];
            ex = LARGO_EXTRA[sim - 257];
            if (ex) {
                v = leer_bits(l, ex);
                if (v < 0) { r = -1; break; }
                largo += (unsigned)v;
            }
            if (huff_simbolo(&d->dist, l, &ds)) { r = -1; break; }
            if (ds > 29) { r = -1; break; }
            dist = DIST_BASE[ds];
            ex = DIST_EXTRA[ds];
            if (ex) {
                v = leer_bits(l, ex);
                if (v < 0) { r = -1; break; }
                dist += (unsigned)v;
            }
            if ((uint64_t)dist > e.pos + (s->ventana ? 32768u : 0u)) { r = -1; break; }
            p = emisor_reserva(&e, largo);
            if (!p) { r = -1; break; }
            if (d->marcas && (uint64_t)dist > e.pos) {
                if (d->nmarcas < d->capmarcas)
                    d->marcas[d->nmarcas++] = (Marcador){e.pos, (uint16_t)dist, (uint16_t)largo};
                else
                    d->marcas_llenas = 1;
            }
            copiar_match(s, p, dist, largo, e.pos);
            emisor_confirma(&e, largo);
        }
    }
    emisor_vuelca(&e);
    return r;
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
    if (!crudo && cabecera_zlib(&p, &m)) {
        if (getenv("ANACLETO_TRAZA")) fprintf(stderr, "inflar_rgb8: bad zlib hdr\n");
        return -1;
    }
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
    int fase;           // 1: longitudes y colas; 2: escritura con ventana; 3: flujo con consumidor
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
    void (*consumir)(void *ctx, const uint8_t *buf, size_t n, uint64_t abs_pos);
    void *consumir_ctx;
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
    if (t->fase == 1 || t->fase == 3) {
        anillo = malloc(32768 + ANILLO_CAP);
        if (!anillo) {
            free(d);
            return -1;
        }
        if (t->fase == 3 && t->ventana) memcpy(anillo, t->ventana, 32768);
        else memset(anillo, 0, 32768);
        d->s.anillo = anillo;
        d->s.anillo_cap = ANILLO_CAP;
        d->s.ventana = t->inicio_bits ? 1 : 0;
        if (t->fase == 3) {
            d->s.base = t->base;
            d->s.consumir = t->consumir;
            d->s.consumir_ctx = t->consumir_ctx;
        }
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
        if (t->fase == 3 && d->s.consumir && d->s.anillo_usado) {
            d->s.consumir(d->s.consumir_ctx, anillo + 32768, d->s.anillo_usado,
                          d->s.base + d->s.pos - d->s.anillo_usado);
        }
        if (t->fase == 1 || t->fase == 3) {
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
            // Verifica que los primeros bytes del payload decodifiquen limpio
            // (descarta falsos positivos de cabecera en streams grandes).
            if (!profundo) {
                uint8_t anillo[32768 + 8192];
                memset(anillo, 0, 32768);
                rascunho->s.anillo = anillo;
                rascunho->s.anillo_cap = 8192;
                rascunho->s.anillo_usado = 0;
                rascunho->s.pos = 0;
                rascunho->s.limite = 4096;
                rascunho->s.ventana = 1;
                int br = bloque_datos(rascunho, &l);
                rascunho->s.anillo = NULL;
                // br==0: EOB limpio; br!=0 solo vale si llenamos la muestra de 4 KB sin error de símbolo.
                if (br != 0 && rascunho->s.pos < 4096) return 0;
            }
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

    if (!crudo && cabecera_zlib(&p, &m)) {
        if (getenv("ANACLETO_TRAZA")) fprintf(stderr, "inflar_rgb8: bad zlib hdr\n");
        return -1;
    }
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

// ------------------------------------------------------------------ flujo RGB8 paralelo + reducción por cajas

typedef struct {
    int64_t src_w, src_h;
    int dst_w, dst_h;
    int dy0, dy1;          // rango de filas destino asignado a este tramo
    uint32_t *acc;         // (dy1 - dy0 + 1) * dst_w * 3
    const uint16_t *dx_lut;
    const uint16_t *dy_lut;
    uint32_t adler;
    int error;
} ReductorTramo;

static void rgb8_consumir(void *ctx, const uint8_t *buf, size_t n, uint64_t abs_pos) {
    ReductorTramo *rt = ctx;
    if (rt->error || n == 0) return;
    rt->adler = adler32_bloque(rt->adler, buf, n);
    uint64_t fila_bytes = (uint64_t)rt->src_w * 3u;
    uint64_t total_bytes = fila_bytes * (uint64_t)rt->src_h;
    if (abs_pos >= total_bytes) return;
    if (n > total_bytes - abs_pos) n = (size_t)(total_bytes - abs_pos);

    int64_t sy = (int64_t)(abs_pos / fila_bytes);
    uint64_t rem = abs_pos % fila_bytes;
    int64_t sx = (int64_t)(rem / 3u);
    int ch = (int)(rem % 3u);
    const uint16_t *dx_lut = rt->dx_lut;
    const uint16_t *dy_lut = rt->dy_lut;
    int dy0 = rt->dy0, dst_w = rt->dst_w;
    size_t i = 0;

    // Alinea al inicio de un píxel (ch == 0).
    while (i < n && ch != 0) {
        int dy = dy_lut[sy] - dy0;
        int dx = dx_lut[sx];
        rt->acc[((size_t)dy * (size_t)dst_w + (size_t)dx) * 3u + (size_t)ch] += buf[i++];
        if (++ch == 3) {
            ch = 0;
            if (++sx == rt->src_w) { sx = 0; sy++; }
        }
    }

    // Bucle rápido por píxeles completos RGB.
    while (i + 3 <= n && sy < rt->src_h) {
        int dy = dy_lut[sy] - dy0;
        uint32_t *fila_acc = rt->acc + (size_t)dy * (size_t)dst_w * 3u;
        size_t px_fila = (size_t)(rt->src_w - sx);
        size_t px_buf = (n - i) / 3u;
        size_t m = px_fila < px_buf ? px_fila : px_buf;
        for (size_t k = 0; k < m; k++, sx++, i += 3) {
            uint32_t *p = fila_acc + (size_t)dx_lut[sx] * 3u;
            p[0] += buf[i];
            p[1] += buf[i + 1];
            p[2] += buf[i + 2];
        }
        if (sx == rt->src_w) { sx = 0; sy++; }
    }

    // Cola parcial (1 o 2 bytes).
    while (i < n && sy < rt->src_h) {
        int dy = dy_lut[sy] - dy0;
        int dx = dx_lut[sx];
        rt->acc[((size_t)dy * (size_t)dst_w + (size_t)dx) * 3u + (size_t)ch] += buf[i++];
        if (++ch == 3) {
            ch = 0;
            if (++sx == rt->src_w) { sx = 0; sy++; }
        }
    }
}

int inflar_paralelo_rgb8_reducir(const uint8_t *src, size_t n, int crudo, int hilos,
                                 int64_t src_w, int64_t src_h,
                                 int dst_w, int dst_h, uint8_t *out_rgb) {
    if (!src || !out_rgb || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return -1;
    if (dst_w > 65535 || dst_h > 65535) return -1;
    // Asegura que la suma máxima de una caja cabe holgadamente en uint32_t.
    uint64_t max_bx = (uint64_t)src_w / (uint64_t)dst_w + 2u;
    uint64_t max_by = (uint64_t)src_h / (uint64_t)dst_h + 2u;
    if (max_bx > 4096u || max_by > 4096u || max_bx * max_by * 255u > UINT32_MAX) return -1;
    if ((uint64_t)src_w > UINT64_MAX / 3u) return -1;
    uint64_t fila_bytes = (uint64_t)src_w * 3u;
    if ((uint64_t)src_h > UINT64_MAX / fila_bytes) return -1;
    uint64_t total_esperado = fila_bytes * (uint64_t)src_h;

    const uint8_t *p = src;
    size_t m = n;
    if (!crudo && cabecera_zlib(&p, &m)) {
        if (getenv("ANACLETO_TRAZA")) fprintf(stderr, "inflar_rgb8: bad zlib hdr\n");
        return -1;
    }

    size_t hilos_ef = hilos > 1 ? (size_t)hilos : 1u;
    size_t objetivo = m / (hilos_ef * 2);
    if (objetivo < (((size_t)1) << 20)) objetivo = ((size_t)1) << 20;
    size_t nt = (m + objetivo - 1) / objetivo;
    if (nt < 2) nt = 2;
    if (nt > MAX_TRAMOS) nt = MAX_TRAMOS;

    uint64_t *fronteras = calloc(nt, sizeof *fronteras);
    Tramo *tramos = calloc(nt, sizeof *tramos);
    ReductorTramo *reductores = calloc(nt, sizeof *reductores);
    pthread_t *ids = calloc(nt, sizeof *ids);
    Decod *rascunho = calloc(1, sizeof *rascunho);
    uint16_t *dx_lut = malloc((size_t)src_w * sizeof *dx_lut);
    uint16_t *dy_lut = malloc((size_t)src_h * sizeof *dy_lut);
    uint32_t *cnt_x = calloc((size_t)dst_w, sizeof *cnt_x);
    uint32_t *cnt_y = calloc((size_t)dst_h, sizeof *cnt_y);
    int res = -1;
    size_t k;

    if (!fronteras || !tramos || !reductores || !ids || !rascunho ||
        !dx_lut || !dy_lut || !cnt_x || !cnt_y)
        goto fin;

    for (int64_t x = 0; x < src_w; x++) {
        uint16_t dx = (uint16_t)((uint64_t)x * (uint64_t)dst_w / (uint64_t)src_w);
        if (dx >= dst_w) dx = (uint16_t)(dst_w - 1);
        dx_lut[x] = dx;
        cnt_x[dx]++;
    }
    for (int64_t y = 0; y < src_h; y++) {
        uint16_t dy = (uint16_t)((uint64_t)y * (uint64_t)dst_h / (uint64_t)src_h);
        if (dy >= dst_h) dy = (uint16_t)(dst_h - 1);
        dy_lut[y] = dy;
        cnt_y[dy]++;
    }

    if (hilos <= 1 || m < (((size_t)4) << 20)) goto secuencial;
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
    if (nt < 2) goto secuencial;

    // Pase 1: longitudes exactas y colas de 32 KB (en paralelo, sin escribir imagen).
    for (k = 0; k < nt; k++) {
        Tramo *t = &tramos[k];
        t->src = p;
        t->n = m;
        t->cap = total_esperado;
        t->inicio_bits = fronteras[k];
        t->fin_bits = (k + 1 < nt) ? fronteras[k + 1] : 0;
        t->ultimo = (k + 1 == nt);
        t->crudo = crudo;
        t->fase = 1;
    }
    if (lanzar_y_esperar(tramos, ids, nt)) goto secuencial;
    uint64_t base = 0;
    for (k = 0; k < nt; k++) {
        if (tramos[k].fallo) goto secuencial;
        if (k + 1 < nt && tramos[k].largo < 32768) goto secuencial;
        tramos[k].base = base;
        tramos[k].largo1 = tramos[k].largo;
        if (base > total_esperado || tramos[k].largo > total_esperado - base) goto secuencial;
        base += tramos[k].largo;
    }
    if (base != total_esperado) goto secuencial;

    // Pase 2: inflado en anillo en paralelo + acumulación directa en cajas.
    for (k = 0; k < nt; k++) {
        Tramo *t = &tramos[k];
        ReductorTramo *rt = &reductores[k];
        uint64_t p0 = t->base;
        uint64_t p1 = t->largo1 ? t->base + t->largo1 - 1 : t->base;
        int64_t sy0 = (int64_t)(p0 / fila_bytes);
        int64_t sy1 = (int64_t)(p1 / fila_bytes);
        if (sy0 >= src_h) sy0 = src_h - 1;
        if (sy1 >= src_h) sy1 = src_h - 1;
        rt->src_w = src_w;
        rt->src_h = src_h;
        rt->dst_w = dst_w;
        rt->dst_h = dst_h;
        rt->dy0 = dy_lut[sy0];
        rt->dy1 = dy_lut[sy1];
        rt->dx_lut = dx_lut;
        rt->dy_lut = dy_lut;
        rt->adler = 1;
        int nrows = rt->dy1 - rt->dy0 + 1;
        rt->acc = calloc((size_t)nrows * (size_t)dst_w * 3u, sizeof *rt->acc);
        if (!rt->acc) goto fin;
        t->fase = 3;
        t->fallo = 0;
        t->ventana = k ? tramos[k - 1].cola : NULL;
        t->consumir = rgb8_consumir;
        t->consumir_ctx = rt;
    }
    if (lanzar_y_esperar(tramos, ids, nt)) goto secuencial;
    uint32_t adler = 1;
    for (k = 0; k < nt; k++) {
        if (tramos[k].fallo || tramos[k].largo != tramos[k].largo1 || reductores[k].error)
            goto secuencial;
        adler = adler32_combinar(adler, reductores[k].adler, tramos[k].largo);
    }
    // Verifica la suma de Adler32 completa: si algún tramo leyó una ventana
    // especulativa distinta de la real, la suma falla y caemos al camino exacto.
    if (!crudo && adler != tramos[nt - 1].adler_esperado) goto secuencial;

    // Combina los acumuladores por fila destino y divide por la cuenta exacta.
    uint64_t *fila_sum = malloc((size_t)dst_w * 3u * sizeof *fila_sum);
    if (!fila_sum) goto fin;
    for (int dy = 0; dy < dst_h; dy++) {
        memset(fila_sum, 0, (size_t)dst_w * 3u * sizeof *fila_sum);
        for (k = 0; k < nt; k++) {
            ReductorTramo *rt = &reductores[k];
            if (dy < rt->dy0 || dy > rt->dy1) continue;
            const uint32_t *src_f = rt->acc + (size_t)(dy - rt->dy0) * (size_t)dst_w * 3u;
            for (size_t i = 0; i < (size_t)dst_w * 3u; i++) fila_sum[i] += src_f[i];
        }
        uint64_t cy = cnt_y[dy];
        uint8_t *dst_f = out_rgb + (size_t)dy * (size_t)dst_w * 3u;
        for (int dx = 0; dx < dst_w; dx++) {
            uint64_t cnt = cy * (uint64_t)cnt_x[dx];
            if (cnt == 0) {
                dst_f[dx * 3] = dst_f[dx * 3 + 1] = dst_f[dx * 3 + 2] = 0;
            } else {
                uint64_t half = cnt / 2u;
                dst_f[dx * 3] = (uint8_t)((fila_sum[dx * 3] + half) / cnt);
                dst_f[dx * 3 + 1] = (uint8_t)((fila_sum[dx * 3 + 1] + half) / cnt);
                dst_f[dx * 3 + 2] = (uint8_t)((fila_sum[dx * 3 + 2] + half) / cnt);
            }
        }
    }
    free(fila_sum);
    res = 0;

secuencial:
    // Respaldo de un solo hilo con búfer en anillo de 64 KB: garantiza nunca
    // reservar la imagen descomprimida completa aunque falle el corte paralelo.
    if (res != 0 && total_esperado > 0 && dst_w > 0 && dst_h > 0 &&
        dx_lut && dy_lut && cnt_x && cnt_y) {
        Tramo t_seq;
        ReductorTramo rt_seq;
        memset(&t_seq, 0, sizeof t_seq);
        memset(&rt_seq, 0, sizeof rt_seq);
        rt_seq.src_w = src_w;
        rt_seq.src_h = src_h;
        rt_seq.dst_w = dst_w;
        rt_seq.dst_h = dst_h;
        rt_seq.dy0 = 0;
        rt_seq.dy1 = dst_h - 1;
        rt_seq.dx_lut = dx_lut;
        rt_seq.dy_lut = dy_lut;
        rt_seq.adler = 1;
        rt_seq.acc = calloc((size_t)dst_h * (size_t)dst_w * 3u, sizeof *rt_seq.acc);
        if (rt_seq.acc) {
            t_seq.src = p;
            t_seq.n = m;
            t_seq.cap = total_esperado;
            t_seq.inicio_bits = 0;
            t_seq.fin_bits = 0;
            t_seq.ultimo = 1;
            t_seq.crudo = crudo;
            t_seq.fase = 3;
            t_seq.consumir = rgb8_consumir;
            t_seq.consumir_ctx = &rt_seq;
            if (decodificar_tramo(&t_seq) == 0 && t_seq.largo == total_esperado &&
                !rt_seq.error && (crudo || rt_seq.adler == t_seq.adler_esperado)) {
                for (int dy = 0; dy < dst_h; dy++) {
                    uint64_t cy = cnt_y[dy];
                    const uint32_t *src_f = rt_seq.acc + (size_t)dy * (size_t)dst_w * 3u;
                    uint8_t *dst_f = out_rgb + (size_t)dy * (size_t)dst_w * 3u;
                    for (int dx = 0; dx < dst_w; dx++) {
                        uint64_t cnt = cy * (uint64_t)cnt_x[dx];
                        if (cnt == 0) {
                            dst_f[dx * 3] = dst_f[dx * 3 + 1] = dst_f[dx * 3 + 2] = 0;
                        } else {
                            uint64_t half = cnt / 2u;
                            dst_f[dx * 3] = (uint8_t)(((uint64_t)src_f[dx * 3] + half) / cnt);
                            dst_f[dx * 3 + 1] = (uint8_t)(((uint64_t)src_f[dx * 3 + 1] + half) / cnt);
                            dst_f[dx * 3 + 2] = (uint8_t)(((uint64_t)src_f[dx * 3 + 2] + half) / cnt);
                        }
                    }
                }
                res = 0;
            } else if (getenv("ANACLETO_TRAZA")) {
                fprintf(stderr, "inflar_rgb8 seq fail: largo=%llu esp=%llu err=%d adler=%08x/%08x\n",
                        (unsigned long long)t_seq.largo, (unsigned long long)total_esperado,
                        rt_seq.error, rt_seq.adler, t_seq.adler_esperado);
            }
            free(rt_seq.acc);
        }
    }

fin:
    if (reductores) {
        for (k = 0; k < nt; k++) free(reductores[k].acc);
    }
    free(cnt_x);
    free(cnt_y);
    free(dx_lut);
    free(dy_lut);
    free(rascunho);
    free(ids);
    free(reductores);
    free(tramos);
    free(fronteras);
    return res;
}

#ifdef ANACLETO_PRUEBAS
// Solo para las pruebas: copia una repetición LZ77 con el camino rápido del
// inflador. 'd' ya tiene 'dist' bytes válidos delante; 'pos' es la posición de
// 'd' dentro del tramo y 'previa' la ventana de 32 KB (solo se usa si la copia
// cruza el inicio del tramo).
void anacleto_copiar(uint8_t *d, unsigned dist, unsigned largo, uint64_t pos, const uint8_t *previa) {
    Salida s;
    memset(&s, 0, sizeof s);
    s.pos = pos;
    s.previa = previa;
    s.ventana = previa != NULL;
    copiar_match(&s, d, dist, largo, pos);
}
#endif
