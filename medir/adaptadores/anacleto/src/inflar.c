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

// clock_gettime, pthread y madvise: en glibc con -std=c11 estricto hace falta
// POSIX; en macOS, Darwin para que sys/mman.h declare madvise.
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "inflar.h"

#include <pthread.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// madvise solo en Apple: en un mmap de fichero de solo lectura, MADV_DONTNEED
// suelta páginas limpias; en tests el stream mide menos de 64 MiB y no se llama.
#if defined(__APPLE__)
#include <sys/mman.h>
#endif

// NEON en ARM (obligatorio en aarch64); fuera de ARM no se compila nada de esto.
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define ANACLETO_NEON 1
#endif

// SSSE3 en x86-64 con GCC/Clang; solo se usa si la CPU lo anuncia.
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define ANACLETO_X86 1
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

#ifdef ANACLETO_X86
// Actualiza Adler con 'm' bytes (múltiplo de 16) usando SSSE3. Da exactamente
// el mismo resultado que el bucle escalar: las sumas son exactas y solo se
// reducen módulo ADLER_BASE por lotes de <= 256 vueltas (4 KB), donde ninguna
// acumulación de 32 bits se desborda.
__attribute__((target("ssse3")))
static uint32_t adler32_ssse3(uint32_t adler, const uint8_t *p, size_t m) {
    uint32_t a = adler & 0xffffu;
    uint32_t b = adler >> 16;
    const __m128i vpesos = _mm_setr_epi8(16, 15, 14, 13, 12, 11, 10, 9,
                                        8, 7, 6, 5, 4, 3, 2, 1);
    const __m128i cero = _mm_setzero_si128();
    const __m128i unos = _mm_set1_epi16(1);
    size_t vueltas = m >> 4;
    size_t k = 0;
    while (k < vueltas) {
        size_t lote = vueltas - k;
        __m128i s1 = _mm_setzero_si128();  // dos sumas de bytes en 64 bits
        __m128i s2 = _mm_setzero_si128();  // suma acumulada de s1, en 64 bits
        __m128i w = _mm_setzero_si128();   // cuatro sumas ponderadas de 32 bits
        size_t j;
        if (lote > 256u) lote = 256u;
        for (j = 0; j < lote; j++) {
            __m128i v = _mm_loadu_si128((const __m128i *)(p + 16 * j));
            s2 = _mm_add_epi64(s2, s1);
            w = _mm_add_epi32(w, _mm_madd_epi16(_mm_maddubs_epi16(v, vpesos), unos));
            s1 = _mm_add_epi64(s1, _mm_sad_epu8(v, cero));
        }
        {
            uint64_t s1_total = (uint64_t)_mm_cvtsi128_si64(s1) +
                                (uint64_t)_mm_cvtsi128_si64(_mm_srli_si128(s1, 8));
            uint64_t s2_total = (uint64_t)_mm_cvtsi128_si64(s2) +
                                (uint64_t)_mm_cvtsi128_si64(_mm_srli_si128(s2, 8));
            uint64_t w_total = (uint64_t)(uint32_t)_mm_cvtsi128_si32(w) +
                               (uint64_t)(uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(w, 4)) +
                               (uint64_t)(uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(w, 8)) +
                               (uint64_t)(uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(w, 12));
            uint64_t bb = (uint64_t)b + 16u * (uint64_t)lote * a + 16u * s2_total + w_total;
            a += (uint32_t)s1_total;
            b = (uint32_t)(bb % ADLER_BASE);
            a %= ADLER_BASE;
        }
        p += lote * 16;
        k += lote;
    }
    return (b << 16) | a;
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
#ifdef ANACLETO_X86
        if (__builtin_cpu_supports("ssse3")) {
            size_t usados = m & ~(size_t)15;
            if (usados) {
                uint32_t r = adler32_ssse3(((uint32_t)b << 16) | a, p, usados);
                a = r & 0xffffu;
                b = r >> 16;
                p += usados;
                m -= usados;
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

#define HUFF_RAPIDO 11
#define HUFF_ENTRADAS 8192u

typedef struct {
    uint16_t valor;  // símbolo, o índice de la subtabla
    uint8_t bits;    // bits que consume la entrada (0 = entrada inválida)
    uint8_t extra;   // bits de la subtabla (0 = hoja)
    uint8_t val2;    // segundo literal empaquetado (solo raíz, bits2 != 0)
    uint8_t bits2;   // bits del segundo literal; 0 = no hay pareja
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
                mem[j] = (EntradaHuff){(uint16_t)i, (uint8_t)l, 0, 0, 0};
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
                mem[raiz->valor + j] = (EntradaHuff){(uint16_t)i, (uint8_t)(l - HUFF_RAPIDO), 0, 0, 0};
        }
    }
    // Tablas de literales/longitudes (nsimb >= 257): si los bits que sobran del
    // índice de 11 bastan para otro literal corto, se guarda la pareja.
    if (nsimb >= 257) {
        uint32_t idx;
        for (idx = 0; idx < (1u << HUFF_RAPIDO); idx++) {
            EntradaHuff *e1 = &mem[idx];
            EntradaHuff e2;
            unsigned resto_bits;
            if (e1->bits == 0 || e1->extra != 0 || e1->valor >= 256) continue;
            if (e1->bits >= HUFF_RAPIDO) continue;
            resto_bits = (unsigned)HUFF_RAPIDO - e1->bits;
            e2 = mem[idx >> e1->bits];
            if (e2.bits == 0 || e2.extra != 0 || e2.valor >= 256) continue;
            if ((unsigned)e2.bits > resto_bits) continue;
            e1->val2 = (uint8_t)e2.valor;
            e1->bits2 = e2.bits;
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
    int prefijo;           // 1 si inflar_prefijo(): parar al llegar a 'limite'
    int truncado;          // 1 si el stream seguía tras llenar 'limite'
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
    uint32_t lit_pack3[1u << HUFF_RAPIDO];
    int fijos;
    Marcador *marcas;
    size_t nmarcas;
    size_t capmarcas;
    int marcas_llenas;
} Decod;

// Empaqueta hasta 3 literales rápidos de la raíz de 11 bits.
// Formato: (b0 << 8) | (b1 << 16) | (b2 << 24) | (cnt << 6) | tot_bits; 0 si no hay.
static void huff_construir_pack3(const Huff *h, uint32_t pack3[1u << HUFF_RAPIDO]) {
    uint32_t idx;
    const uint32_t mascara = (1u << HUFF_RAPIDO) - 1u;
    for (idx = 0; idx < (1u << HUFF_RAPIDO); idx++) {
        uint32_t bits = idx;
        unsigned used = 0, cnt = 0;
        uint8_t b0 = 0, b1 = 0, b2 = 0;
        while (cnt < 3u && used < (unsigned)HUFF_RAPIDO) {
            EntradaHuff e = h->tabla[bits & mascara];
            if (e.bits == 0 || e.extra != 0 || e.valor >= 256) break;
            if (used + (unsigned)e.bits > (unsigned)HUFF_RAPIDO) break;
            if (cnt == 0) b0 = (uint8_t)e.valor;
            else if (cnt == 1) b1 = (uint8_t)e.valor;
            else b2 = (uint8_t)e.valor;
            bits >>= e.bits;
            used += (unsigned)e.bits;
            cnt++;
        }
        if (cnt == 0)
            pack3[idx] = 0;
        else
            pack3[idx] = ((uint32_t)b0 << 8) | ((uint32_t)b1 << 16) | ((uint32_t)b2 << 24) |
                         (cnt << 6) | used;
    }
}

static void huff_fijos(Decod *d) {
    uint8_t largos[288];
    int i;
    if (d->fijos) return;
    for (i = 0; i < 144; i++) largos[i] = 8;
    for (; i < 256; i++) largos[i] = 9;
    for (; i < 280; i++) largos[i] = 7;
    for (; i < 288; i++) largos[i] = 8;
    (void)huff_construir(&d->lit, d->mem_lit, largos, 288, 15);
    huff_construir_pack3(&d->lit, d->lit_pack3);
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
    huff_construir_pack3(&d->lit, d->lit_pack3);
    if (huff_construir(&d->dist, d->mem_dist, largos + hlit, hdist, 15)) return -1;
    return 0;
}

// Copia 'n' bytes del stream a la salida (tras alinear a byte).
static int emitir(Lector *l, Salida *s, size_t n) {
    while (n) {
        size_t m = n;
        size_t hecho = 0;
        int trunc = 0;
        uint8_t *d;
        if (m > ((size_t)1 << 16)) m = (size_t)1 << 16;
        if (s->prefijo && s->base + s->pos + m > s->limite) {
            size_t caben = (size_t)(s->limite - (s->base + s->pos));
            if (caben == 0) {
                s->truncado = 1;
                return -1;
            }
            m = caben;
            trunc = 1;
        }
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
        if (trunc) {
            s->truncado = 1;
            return -1;
        }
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
        // Camino rápido: varios símbolos sin comprobaciones ni memoria por
        // cada uno. Solo entra con hueco de sobra en la salida y bytes de
        // sobra en la entrada; ante cualquier caso dudoso (subtabla, bits de
        // menos, límite) restaura el estado y lo deja al camino exacto.
        if (!d->marcas && (size_t)(e.fin - e.out) >= 276 &&
            (size_t)(l->fin - l->p) >= 8) {
            const uint32_t mascara = (1u << HUFF_RAPIDO) - 1u;
            uint64_t bits = l->bits;
            int nbits = l->nbits;
            const uint8_t *p = l->p;
            const uint8_t *pfin = l->fin - 8;
            uint8_t *out = e.out;
            // Margen de 276: 258 de un match máximo + 16 de una escritura de
            // 8 bytes desbordada + holgura.
            uint8_t *ofin = e.fin - 276;
            uint64_t pos = e.pos;
            int fin = 0;
            while (out <= ofin && p <= pfin && pos < s->limite) {
                // Estado antes del símbolo: restaurarlo deshace la recarga y
                // todo lo consumido en esta vuelta, y el camino exacto lo
                // rehace igual (p nunca se pasó de l->fin al recargar).
                uint64_t bits0 = bits;
                int nbits0 = nbits;
                const uint8_t *p0 = p;
                EntradaHuff el, ed;
                unsigned largo, dist;
                int ex, dex;
                if (nbits < 42) {
                    // Tras esto nbits >= 56: caben de sobra los 11+5+11+13
                    // bits (40) de un símbolo de longitud máximo.
                    unsigned k = (unsigned)(64 - nbits) >> 3;
                    bits |= cargar64_le(p) << nbits;
                    p += k;
                    nbits += (int)(k * 8);
                }
                // pack3: hasta 3 literales de la raíz de 11 bits. Escritura
                // de cuenta exacta (fase 2 sin anillo: ni un byte de más).
                if (nbits >= HUFF_RAPIDO && out <= ofin && pos + 3u <= s->limite) {
                    uint32_t pk = d->lit_pack3[bits & mascara];
                    if (pk != 0) {
                        unsigned cnt = (pk >> 6) & 3u;
                        unsigned b_used = pk & 63u;
                        out[0] = (uint8_t)(pk >> 8);
                        if (cnt >= 2u) out[1] = (uint8_t)(pk >> 16);
                        if (cnt == 3u) out[2] = (uint8_t)(pk >> 24);
                        out += cnt;
                        pos += cnt;
                        bits >>= b_used;
                        nbits -= (int)b_used;
                        if (nbits >= HUFF_RAPIDO && out <= ofin && pos + 3u <= s->limite) {
                            pk = d->lit_pack3[bits & mascara];
                            if (pk != 0) {
                                cnt = (pk >> 6) & 3u;
                                b_used = pk & 63u;
                                out[0] = (uint8_t)(pk >> 8);
                                if (cnt >= 2u) out[1] = (uint8_t)(pk >> 16);
                                if (cnt == 3u) out[2] = (uint8_t)(pk >> 24);
                                out += cnt;
                                pos += cnt;
                                bits >>= b_used;
                                nbits -= (int)b_used;
                            }
                        }
                        continue;
                    }
                }
                el = d->lit.tabla[bits & mascara];
                if (el.bits == 0 || el.extra != 0 || nbits < (int)el.bits) {
                    bits = bits0;
                    nbits = nbits0;
                    p = p0;
                    break;
                }
                bits >>= el.bits;
                nbits -= el.bits;
                if (el.valor < 256) {
                    int rep;
                    *out++ = (uint8_t)el.valor;
                    pos++;
                    // Pareja empaquetada: bits1 ya restados; bits2 se miran
                    // aparte. Si solo queda un hueco, no se consume val2.
                    if (el.bits2 != 0 && nbits >= (int)el.bits2 &&
                        out <= ofin && pos < s->limite) {
                        *out++ = el.val2;
                        pos++;
                        bits >>= el.bits2;
                        nbits -= (int)el.bits2;
                    }
                    // Hasta 4 literales más sin recargar 'bits' ni comprobar
                    // 'p': solo se gasta lo que ya hay en el lookahead.
                    for (rep = 0; rep < 4 && out <= ofin && pos < s->limite && nbits >= HUFF_RAPIDO; rep++) {
                        EntradaHuff ex_lit = d->lit.tabla[bits & mascara];
                        if (ex_lit.bits == 0 || ex_lit.extra != 0 || ex_lit.valor >= 256) break;
                        if (nbits < (int)ex_lit.bits) break;
                        *out++ = (uint8_t)ex_lit.valor;
                        pos++;
                        bits >>= ex_lit.bits;
                        nbits -= ex_lit.bits;
                        if (ex_lit.bits2 != 0 && nbits >= (int)ex_lit.bits2 &&
                            out <= ofin && pos < s->limite && rep < 3) {
                            *out++ = ex_lit.val2;
                            pos++;
                            bits >>= ex_lit.bits2;
                            nbits -= (int)ex_lit.bits2;
                            rep++;
                        }
                    }
                    continue;
                }
                if (el.valor == 256) {
                    fin = 1;
                    break;
                }
                if (el.valor > 285) {
                    r = -1;
                    break;
                }
                largo = LARGO_BASE[el.valor - 257];
                ex = LARGO_EXTRA[el.valor - 257];
                if (nbits < ex) {
                    bits = bits0;
                    nbits = nbits0;
                    p = p0;
                    break;
                }
                largo += (unsigned)(bits & ((((uint64_t)1) << ex) - 1u));
                bits >>= ex;
                nbits -= ex;
                ed = d->dist.tabla[bits & mascara];
                if (ed.bits == 0 || ed.extra != 0 || nbits < (int)ed.bits || ed.valor > 29) {
                    bits = bits0;
                    nbits = nbits0;
                    p = p0;
                    break;
                }
                bits >>= ed.bits;
                nbits -= ed.bits;
                dist = DIST_BASE[ed.valor];
                dex = DIST_EXTRA[ed.valor];
                if (nbits < dex) {
                    bits = bits0;
                    nbits = nbits0;
                    p = p0;
                    break;
                }
                dist += (unsigned)(bits & ((((uint64_t)1) << dex) - 1u));
                bits >>= dex;
                nbits -= dex;
                // En el anillo, out - dist sigue dentro de la reserva: la
                // ventana de 32 KB ocupa justo lo que hay delante del área de
                // trabajo y dist <= 32768, así que nunca baja de anillo.
                if ((uint64_t)dist > pos + (s->ventana ? 32768u : 0u) ||
                    (!s->anillo && (uint64_t)dist > pos) || (uint64_t)largo > s->limite - pos) {
                    bits = bits0;
                    nbits = nbits0;
                    p = p0;
                    break;
                }
                if (s->anillo && dist >= 8) {
                    // Wild-copy de 8 en 8: dist >= 8 garantiza que la fuente
                    // de cada bloque de 8 bytes queda antes del destino, así
                    // que el solapamiento se expande bien. Solo en el anillo:
                    // ahí el margen de ofin cubre el desbordamiento de la
                    // última escritura. Sin anillo (fase 2) los tramos
                    // comparten 'dst' y escribir de más pisaría el tramo
                    // siguiente, así que se copia exacto.
                    size_t off = 0;
                    do {
                        uint64_t w;
                        memcpy(&w, out - dist + off, 8);
                        memcpy(out + off, &w, 8);
                        off += 8;
                    } while (off < largo);
                } else if (dist >= largo) {
                    // Copia exacta sin escribir ni un byte más allá de
                    // out + largo (obligatorio en fase 2), sin llamada a memmove.
                    const uint8_t *src_m = out - dist;
                    if (largo <= 16) {
                        if (largo >= 8) {
                            uint64_t a, b;
                            memcpy(&a, src_m, 8);
                            memcpy(&b, src_m + largo - 8, 8);
                            memcpy(out, &a, 8);
                            memcpy(out + largo - 8, &b, 8);
                        } else if (largo >= 4) {
                            uint32_t a, b;
                            memcpy(&a, src_m, 4);
                            memcpy(&b, src_m + largo - 4, 4);
                            memcpy(out, &a, 4);
                            memcpy(out + largo - 4, &b, 4);
                        } else {
                            out[0] = src_m[0];
                            if (largo > 1) out[1] = src_m[1];
                            if (largo > 2) out[2] = src_m[2];
                        }
                    } else {
                        size_t off = 0;
                        for (; off + 16 <= largo; off += 16) {
                            uint64_t a, b;
                            memcpy(&a, src_m + off, 8);
                            memcpy(&b, src_m + off + 8, 8);
                            memcpy(out + off, &a, 8);
                            memcpy(out + off + 8, &b, 8);
                        }
                        uint64_t a, b;
                        memcpy(&a, src_m + largo - 16, 8);
                        memcpy(&b, src_m + largo - 8, 8);
                        memcpy(out + largo - 16, &a, 8);
                        memcpy(out + largo - 8, &b, 8);
                    }
                } else if (dist == 1) {
                    memset(out, out[-1], largo);
                } else {
                    copiar_match(s, out, dist, largo, pos);
                }
                out += largo;
                pos += largo;
            }
            l->bits = bits;
            l->nbits = nbits;
            l->p = p;
            e.out = out;
            e.pos = pos;
            if (fin || r != 0) break;
        }
        if (huff_simbolo(&d->lit, l, &sim)) { r = -1; break; }
        if (sim < 256) {
            uint8_t *p = emisor_reserva(&e, 1);
            if (!p) {
                if (s->prefijo && e.pos == s->limite) s->truncado = 1;
                r = -1;
                break;
            }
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
            if (!p) {
                if (s->prefijo) {
                    if (e.pos < s->limite) {
                        size_t caben = (size_t)(s->limite - e.pos);
                        copiar_match(s, e.out, dist, (unsigned)caben, e.pos);
                        emisor_confirma(&e, caben);
                    }
                    s->truncado = 1;
                }
                r = -1;
                break;
            }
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

// -------------------------------------------------- anillo simbólico uint16_t

// Salida del pase 1 interior en un anillo de uint16_t: la ventana inicial lleva
// índices simbólicos (0x8000 | i) que después se resuelven en serie contra la
// cola exacta del tramo anterior. Los bytes producidos van con el bit alto a 0,
// así que un valor simbólico nunca se confunde con uno real.
typedef struct {
    uint16_t *anillo;  // [ventana 32768][trabajo]
    size_t cap;
    uint16_t *out;     // siguiente elemento libre del área de trabajo
    uint16_t *fin;     // fin del hueco contiguo
    uint64_t pos;      // elementos producidos en el tramo
    uint64_t limite;
    size_t tope;       // 0 = anillo circular; si no, crecimiento lineal hasta 'tope'
} EmisorU16;

static inline void emisor_u16_inicia(EmisorU16 *e, uint16_t *anillo, size_t cap, uint64_t limite) {
    e->anillo = anillo;
    e->cap = cap;
    e->out = anillo + 32768;
    e->fin = anillo + 32768 + cap;
    e->pos = 0;
    e->limite = limite;
    e->tope = 0;
}

static inline uint16_t *emisor_u16_reserva(EmisorU16 *e, size_t n) {
    if (n > e->limite - e->pos) return NULL;
    if (e->tope) {
        if (n > e->tope || e->pos + n > e->tope) return NULL;
        if (n > (size_t)(e->fin - e->out)) {
            size_t usado = (size_t)e->pos;
            size_t nuevo = e->cap ? e->cap * 2u : 1024u;
            uint16_t *nb;
            if (nuevo < usado + n + 276u) nuevo = usado + n + 276u;
            if (nuevo > e->tope) nuevo = e->tope;
            if (usado + n > nuevo) return NULL;
            nb = realloc(e->anillo, (32768u + nuevo + 276u) * sizeof *nb);
            if (!nb) return NULL;
            e->anillo = nb;
            e->cap = nuevo;
            e->out = nb + 32768 + usado;
            e->fin = nb + 32768 + nuevo;
        }
        return e->out;
    }
    if (n > e->cap) return NULL;
    if (n > (size_t)(e->fin - e->out)) {
        // conservar los últimos 32 KB delante del área de trabajo
        memmove(e->anillo, e->out - 32768, 32768u * sizeof *e->anillo);
        e->out = e->anillo + 32768;
    }
    return e->out;
}

// Copia 'largo' elementos uint16_t tomados de 'dist' posiciones atrás.
static void copiar_match_u16(uint16_t *d, unsigned dist, unsigned largo) {
    unsigned i;
    if (dist == 1) {
        uint16_t v = d[-1];
        for (i = 0; i < largo; i++) d[i] = v;
        return;
    }
    if (dist >= 4) {
        // bloques de 4 uint16 (8 bytes): la fuente de cada bloque queda antes
        // del destino, así que el solapamiento se expande bien.
        unsigned off = 0;
        while (off + 4 <= largo) {
            uint64_t w;
            memcpy(&w, d - dist + off, sizeof w);
            memcpy(d + off, &w, sizeof w);
            off += 4;
        }
        for (; off < largo; off++) d[off] = d[(ptrdiff_t)off - (ptrdiff_t)dist];
        return;
    }
    // dist 2 y 3: el índice fuente puede ser negativo (ventana anterior), así
    // que la resta va en con signo para no desbordar.
    for (i = 0; i < largo; i++) d[i] = d[(ptrdiff_t)i - (ptrdiff_t)dist];
}

static int emitir_u16(Lector *l, EmisorU16 *e, size_t n) {
    while (n) {
        size_t m = n;
        size_t hecho = 0;
        uint16_t *d;
        if (m > ((size_t)1 << 16)) m = (size_t)1 << 16;
        d = emisor_u16_reserva(e, m);
        if (!d) return -1;
        while (hecho < m && l->nbits >= 8) {
            d[hecho++] = (uint16_t)(uint8_t)l->bits;
            l->bits >>= 8;
            l->nbits -= 8;
        }
        if (hecho < m) {
            size_t disp = (size_t)(l->fin - l->p);
            size_t k = m - hecho;
            size_t j;
            if (k > disp) k = disp;
            if (k) {
                for (j = 0; j < k; j++) d[hecho + j] = (uint16_t)l->p[j];
                l->p += k;
                hecho += k;
                l->bits &= (((uint64_t)1) << l->nbits) - 1;
            }
        }
        if (hecho < m) return -1;
        e->out += m;
        e->pos += m;
        n -= m;
    }
    return 0;
}

static int bloque_almacenado_u16(Lector *l, EmisorU16 *e) {
    int resto = l->nbits & 7;
    int len, nlen;
    l->bits >>= resto;
    l->nbits -= resto;
    len = leer_bits(l, 16);
    nlen = leer_bits(l, 16);
    if (len < 0 || nlen < 0) return -1;
    if (((len ^ 0xffff) & 0xffff) != nlen) return -1;
    return emitir_u16(l, e, (size_t)len);
}

static int bloque_datos_u16(Decod *d, Lector *l, EmisorU16 *e) {
    int r = 0;
    for (;;) {
        int sim;
        // Mismo bucle rápido con lookahead que bloque_datos(), pero emitiendo
        // uint16_t. Ante cualquier caso dudoso restaura el estado y deja el
        // símbolo al camino exacto.
        if (e->tope && (size_t)(e->fin - e->out) < 276u + 258u) {
            uint16_t *tmp = emisor_u16_reserva(e, 276u + 258u);
            (void)tmp;
        }
        if ((size_t)(e->fin - e->out) >= 276 && (size_t)(l->fin - l->p) >= 8) {
            const uint32_t mascara = (1u << HUFF_RAPIDO) - 1u;
            uint64_t bits = l->bits;
            int nbits = l->nbits;
            const uint8_t *p = l->p;
            const uint8_t *pfin = l->fin - 8;
            uint16_t *out = e->out;
            uint16_t *ofin = e->fin - 276;
            uint64_t pos = e->pos;
            int fin = 0;
            while (out <= ofin && p <= pfin && pos < e->limite) {
                uint64_t bits0 = bits;
                int nbits0 = nbits;
                const uint8_t *p0 = p;
                EntradaHuff el, ed;
                unsigned largo, dist;
                int ex, dex;
                if (nbits < 42) {
                    unsigned k = (unsigned)(64 - nbits) >> 3;
                    bits |= cargar64_le(p) << nbits;
                    p += k;
                    nbits += (int)(k * 8);
                }
                // pack3: hasta 3 literales por búsqueda en la raíz de 11 bits.
                if (nbits >= HUFF_RAPIDO && out <= ofin && pos + 3u <= e->limite) {
                    uint32_t pk = d->lit_pack3[bits & mascara];
                    if (pk != 0) {
                        unsigned cnt = (pk >> 6) & 3u;
                        unsigned b_used = pk & 63u;
                        out[0] = (uint8_t)(pk >> 8);
                        if (cnt >= 2u) out[1] = (uint8_t)(pk >> 16);
                        if (cnt == 3u) out[2] = (uint8_t)(pk >> 24);
                        out += cnt;
                        pos += cnt;
                        bits >>= b_used;
                        nbits -= (int)b_used;
                        if (nbits >= HUFF_RAPIDO && out <= ofin && pos + 3u <= e->limite) {
                            pk = d->lit_pack3[bits & mascara];
                            if (pk != 0) {
                                cnt = (pk >> 6) & 3u;
                                b_used = pk & 63u;
                                out[0] = (uint8_t)(pk >> 8);
                                if (cnt >= 2u) out[1] = (uint8_t)(pk >> 16);
                                if (cnt == 3u) out[2] = (uint8_t)(pk >> 24);
                                out += cnt;
                                pos += cnt;
                                bits >>= b_used;
                                nbits -= (int)b_used;
                            }
                        }
                        continue;
                    }
                }
                el = d->lit.tabla[bits & mascara];
                if (el.bits == 0 || el.extra != 0 || nbits < (int)el.bits) {
                    bits = bits0;
                    nbits = nbits0;
                    p = p0;
                    break;
                }
                bits >>= el.bits;
                nbits -= el.bits;
                if (el.valor < 256) {
                    int rep;
                    *out++ = (uint16_t)el.valor;
                    pos++;
                    if (el.bits2 != 0 && nbits >= (int)el.bits2 &&
                        out <= ofin && pos < e->limite) {
                        *out++ = (uint16_t)el.val2;
                        pos++;
                        bits >>= el.bits2;
                        nbits -= (int)el.bits2;
                    }
                    // Hasta 4 literales más solo con el lookahead ya cargado.
                    for (rep = 0; rep < 4 && out <= ofin && pos < e->limite && nbits >= HUFF_RAPIDO; rep++) {
                        EntradaHuff ex_lit = d->lit.tabla[bits & mascara];
                        if (ex_lit.bits == 0 || ex_lit.extra != 0 || ex_lit.valor >= 256) break;
                        if (nbits < (int)ex_lit.bits) break;
                        *out++ = (uint16_t)ex_lit.valor;
                        pos++;
                        bits >>= ex_lit.bits;
                        nbits -= ex_lit.bits;
                        if (ex_lit.bits2 != 0 && nbits >= (int)ex_lit.bits2 &&
                            out <= ofin && pos < e->limite && rep < 3) {
                            *out++ = (uint16_t)ex_lit.val2;
                            pos++;
                            bits >>= ex_lit.bits2;
                            nbits -= (int)ex_lit.bits2;
                            rep++;
                        }
                    }
                    continue;
                }
                if (el.valor == 256) {
                    fin = 1;
                    break;
                }
                if (el.valor > 285) {
                    r = -1;
                    break;
                }
                largo = LARGO_BASE[el.valor - 257];
                ex = LARGO_EXTRA[el.valor - 257];
                if (nbits < ex) {
                    bits = bits0;
                    nbits = nbits0;
                    p = p0;
                    break;
                }
                largo += (unsigned)(bits & ((((uint64_t)1) << ex) - 1u));
                bits >>= ex;
                nbits -= ex;
                ed = d->dist.tabla[bits & mascara];
                if (ed.bits == 0 || ed.extra != 0 || nbits < (int)ed.bits || ed.valor > 29) {
                    bits = bits0;
                    nbits = nbits0;
                    p = p0;
                    break;
                }
                bits >>= ed.bits;
                nbits -= ed.bits;
                dist = DIST_BASE[ed.valor];
                dex = DIST_EXTRA[ed.valor];
                if (nbits < dex) {
                    bits = bits0;
                    nbits = nbits0;
                    p = p0;
                    break;
                }
                dist += (unsigned)(bits & ((((uint64_t)1) << dex) - 1u));
                bits >>= dex;
                nbits -= dex;
                // La ventana simbólica ocupa siempre 32768 elementos delante.
                if ((uint64_t)dist > pos + 32768u || (uint64_t)largo > e->limite - pos) {
                    bits = bits0;
                    nbits = nbits0;
                    p = p0;
                    break;
                }
                if (dist >= 4) {
                    // Wild-copy de 4 uint16 (8 bytes): dist >= 4 garantiza que
                    // la fuente de cada bloque queda antes del destino.
                    size_t off = 0;
                    do {
                        uint64_t w;
                        memcpy(&w, out - dist + off, 8);
                        memcpy(out + off, &w, 8);
                        off += 4;
                    } while (off < largo);
                } else if (dist == 1) {
                    uint16_t v = out[-1];
                    unsigned j;
                    for (j = 0; j < largo; j++) out[j] = v;
                } else {
                    copiar_match_u16(out, dist, largo);
                }
                out += largo;
                pos += largo;
            }
            l->bits = bits;
            l->nbits = nbits;
            l->p = p;
            e->out = out;
            e->pos = pos;
            if (fin || r != 0) break;
        }
        if (huff_simbolo(&d->lit, l, &sim)) {
            r = -1;
            break;
        }
        if (sim < 256) {
            uint16_t *p = emisor_u16_reserva(e, 1);
            if (!p) {
                r = -1;
                break;
            }
            *p = (uint16_t)sim;
            e->out++;
            e->pos++;
        } else if (sim == 256) {
            break;
        } else {
            unsigned largo, dist;
            int ex, ds, v;
            uint16_t *p;
            if (sim > 285) {
                r = -1;
                break;
            }
            largo = LARGO_BASE[sim - 257];
            ex = LARGO_EXTRA[sim - 257];
            if (ex) {
                v = leer_bits(l, ex);
                if (v < 0) {
                    r = -1;
                    break;
                }
                largo += (unsigned)v;
            }
            if (huff_simbolo(&d->dist, l, &ds)) {
                r = -1;
                break;
            }
            if (ds > 29) {
                r = -1;
                break;
            }
            dist = DIST_BASE[ds];
            ex = DIST_EXTRA[ds];
            if (ex) {
                v = leer_bits(l, ex);
                if (v < 0) {
                    r = -1;
                    break;
                }
                dist += (unsigned)v;
            }
            // La ventana simbólica ocupa siempre 32768 elementos delante.
            if ((uint64_t)dist > e->pos + 32768u) {
                r = -1;
                break;
            }
            p = emisor_u16_reserva(e, largo);
            if (!p) {
                r = -1;
                break;
            }
            copiar_match_u16(p, dist, largo);
            e->out += largo;
            e->pos += largo;
        }
    }
    return r;
}

static int decodificar_u16(Decod *d, Lector *l, EmisorU16 *e, uint64_t fin_bits, int hasta_final,
                           int *final_visto, int permitir_rebase) {
    for (;;) {
        uint64_t bp = lector_bitpos(l);
        int bfinal, btype;
        if (fin_bits && bp >= fin_bits) {
            if (permitir_rebase) return 0;
            return bp == fin_bits ? 0 : -1;
        }
        bfinal = leer_bits(l, 1);
        btype = leer_bits(l, 2);
        if (bfinal < 0 || btype < 0) return -1;
        if (btype == 0) {
            if (bloque_almacenado_u16(l, e)) return -1;
        } else if (btype == 1) {
            huff_fijos(d);
            if (bloque_datos_u16(d, l, e)) return -1;
        } else if (btype == 2) {
            if (bloque_dinamico(d, l)) return -1;
            if (bloque_datos_u16(d, l, e)) return -1;
        } else {
            return -1;
        }
        if (bfinal) {
            if (final_visto) *final_visto = 1;
            if (hasta_final || permitir_rebase) return 0;
        }
    }
}

// Decodifica bloques desde la posición actual.
// 'fin_bits' != 0: parar al empezar un bloque justo en ese bit.
// 'hasta_final': parar tras el bloque con BFINAL.
// 'permitir_rebase': si el bloque anterior rebasó fin_bits, aceptar y dejar
// el bitpos exacto (oleadas); si no, exigir coincidencia exacta.
static int decodificar(Decod *d, Lector *l, uint64_t fin_bits, int hasta_final, int *final_visto,
                       int permitir_rebase) {
    for (;;) {
        uint64_t bp = lector_bitpos(l);
        int bfinal, btype;
        if (fin_bits && bp >= fin_bits) {
            if (permitir_rebase) return 0;
            return bp == fin_bits ? 0 : -1;
        }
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
            if (hasta_final || permitir_rebase) return 0;
        }
    }
}

// ------------------------------------------------------------------ camino secuencial

// Sonda: acumula Adler-32 de cada tramo que el anillo desaloja.
typedef struct {
    uint32_t adler;
} SondaAdler;

static void sonda_consumir(void *ctx, const uint8_t *buf, size_t n, uint64_t abs_pos) {
    SondaAdler *s = ctx;
    (void)abs_pos;
    if (!s || !buf || n == 0) return;
    s->adler = adler32_bloque(s->adler, buf, n);
}

// Decodifica en un anillo de 32 KiB + área de trabajo, sin guardar la salida.
static ptrdiff_t serie_sonda(const uint8_t *src, size_t n, int crudo, uint64_t *fin_bits) {
    Lector l;
    Decod d;
    SondaAdler sonda;
    uint8_t *anillo;
    int final = 0;
    const size_t trabajo = 65536u;
    anillo = malloc(32768u + trabajo);
    if (!anillo) return -1;
    memset(&d.s, 0, sizeof d.s);
    d.lit = (Huff){0};
    d.dist = (Huff){0};
    d.cl = (Huff){0};
    d.fijos = 0;
    d.marcas = NULL;
    d.nmarcas = 0;
    d.capmarcas = 0;
    d.marcas_llenas = 0;
    d.s.dst = NULL;
    d.s.limite = UINT64_MAX;
    d.s.anillo = anillo;
    d.s.anillo_cap = trabajo;
    d.s.anillo_usado = 0;
    sonda.adler = 1;
    d.s.consumir = sonda_consumir;
    d.s.consumir_ctx = &sonda;
    lector_init(&l, src, n);
    if (decodificar(&d, &l, 0, 1, &final, 0) || !final) {
        free(anillo);
        return -1;
    }
    if (d.s.anillo_usado) {
        sonda_consumir(&sonda, anillo + 32768, d.s.anillo_usado,
                       d.s.pos - d.s.anillo_usado);
    }
    if (fin_bits) *fin_bits = lector_bitpos(&l);
    if (!crudo) {
        size_t by = (size_t)((lector_bitpos(&l) + 7u) / 8u);
        uint32_t esperado;
        if (by + 4u > n) {
            free(anillo);
            return -1;
        }
        esperado = ((uint32_t)src[by] << 24) | ((uint32_t)src[by + 1] << 16) |
                   ((uint32_t)src[by + 2] << 8) | src[by + 3];
        if (esperado != sonda.adler) {
            free(anillo);
            return -1;
        }
    }
    free(anillo);
    if (d.s.pos > (uint64_t)PTRDIFF_MAX) return PTRDIFF_MAX;
    return (ptrdiff_t)d.s.pos;
}

// Decodifica el stream DEFLATE entero; deja en 'fin_bits' dónde acaba.
static ptrdiff_t serie(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, uint64_t *fin_bits) {
    Lector l;
    Decod d;
    int final = 0;
    // Solo hace falta la cabecera: las tablas se construyen por completo en
    // huff_construir() (que limpia su raíz) y huff_fijos() se llama cuando
    // !d.fijos.
    memset(&d.s, 0, sizeof d.s);
    d.lit = (Huff){0};
    d.dist = (Huff){0};
    d.cl = (Huff){0};
    d.fijos = 0;
    d.marcas = NULL;
    d.nmarcas = 0;
    d.capmarcas = 0;
    d.marcas_llenas = 0;
    d.s.dst = dst;
    d.s.limite = cap;
    lector_init(&l, src, n);
    if (decodificar(&d, &l, 0, 1, &final, 0)) return -1;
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

ptrdiff_t inflar_consumido(const uint8_t *src, size_t n, uint8_t *dst,
                           size_t cap, int crudo, size_t *consumido) {
    const uint8_t *p = src;
    size_t m = n;
    size_t cab = 0;
    uint64_t fin_bits = 0;
    ptrdiff_t r;
    int sonda;
    if (!src) return -1;
    sonda = (dst == NULL && cap == 0);
    if (!dst && cap != 0) return -1;
    if (!sonda && !dst) return -1;
    if (!crudo) {
        if (cabecera_zlib(&p, &m)) return -1;
        cab = 2;
    }
    if (sonda) {
        r = serie_sonda(p, m, crudo, &fin_bits);
    } else {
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
    }
    if (r < 0) return -1;
    if (consumido) {
        size_t by = (size_t)((fin_bits + 7u) / 8u);
        size_t cola = crudo ? 0u : 4u;
        if (by > m || cola > m - by) return -1;
        if (cab > SIZE_MAX - by - cola) return -1;
        *consumido = cab + by + cola;
        if (*consumido > n) return -1;
    }
    return r;
}

ptrdiff_t inflar(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, int crudo) {
    if (!src || !dst) return -1;
    return inflar_consumido(src, n, dst, cap, crudo, NULL);
}

ptrdiff_t inflar_prefijo(const uint8_t *src, size_t n, uint8_t *dst, size_t cap,
                         int crudo, int *truncado) {
    const uint8_t *p = src;
    size_t m = n;
    uint8_t dummy = 0;
    Lector l;
    Decod d;
    int final = 0;
    int err;
    if (truncado) *truncado = 0;
    if (!src || (cap > 0 && !dst) || cap > (size_t)PTRDIFF_MAX) return -1;
    if (!crudo && cabecera_zlib(&p, &m)) return -1;
    memset(&d.s, 0, sizeof d.s);
    d.lit = (Huff){0};
    d.dist = (Huff){0};
    d.cl = (Huff){0};
    d.fijos = 0;
    d.marcas = NULL;
    d.nmarcas = 0;
    d.capmarcas = 0;
    d.marcas_llenas = 0;
    d.s.dst = dst ? dst : &dummy;
    d.s.limite = cap;
    d.s.prefijo = 1;
    d.s.truncado = 0;
    lector_init(&l, p, m);
    err = decodificar(&d, &l, 0, 1, &final, 0);
    if (d.s.truncado) {
        if (truncado) *truncado = 1;
        return (ptrdiff_t)d.s.pos;
    }
    if (err || !final) return -1;
    if (!crudo) {
        uint64_t fin_bits = lector_bitpos(&l);
        size_t by = (size_t)((fin_bits + 7u) / 8u);
        uint32_t esperado, real;
        if (by + 4u > m) return -1;
        esperado = ((uint32_t)p[by] << 24) | ((uint32_t)p[by + 1] << 16) |
                   ((uint32_t)p[by + 2] << 8) | p[by + 3];
        real = adler32_bloque(1, d.s.dst, (size_t)d.s.pos);
        if (esperado != real) return -1;
    }
    return (ptrdiff_t)d.s.pos;
}

// ------------------------------------------------------------------ camino paralelo

#define ANILLO_CAP (((size_t)1) << 18)
#define MARGEN_BITS (((uint64_t)1) << 19)       // 64 KB alrededor del objetivo
#define SEPARACION_MIN (((uint64_t)8) * 4096)   // 4 KB entre fronteras
#define MAX_TRAMOS 64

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
    uint16_t *cola16;  // pase 1 interior: cola simbólica pendiente de resolver
    const uint8_t *ventana;
    Marcador *marcas;
    size_t nmarcas;
    int marcas_llenas;
    uint32_t adler;
    uint32_t adler_esperado;
    void (*consumir)(void *ctx, const uint8_t *buf, size_t n, uint64_t abs_pos);
    void *consumir_ctx;
} Tramo;

// Pase 1 interior: decodifica en un anillo uint16_t con la ventana simbólica y
// deja los últimos 32 KB en t->cola16 para resolverlos en serie después.
static int decodificar_tramo_u16(Tramo *t) {
    Decod *d = calloc(1, sizeof *d);
    uint16_t *anillo16 = NULL;
    EmisorU16 e;
    Lector l;
    int final = 0;
    int r;
    size_t i;
    if (!d) return -1;
    anillo16 = malloc((32768u + ANILLO_CAP) * sizeof *anillo16);
    if (!anillo16) {
        free(d);
        return -1;
    }
    for (i = 0; i < 32768u; i++) anillo16[i] = (uint16_t)(0x8000u | i);
    lector_en(&l, t->src, t->n, t->inicio_bits);
    emisor_u16_inicia(&e, anillo16, ANILLO_CAP, t->cap);
    r = decodificar_u16(d, &l, &e, t->fin_bits, t->ultimo, &final, 0);
    if (r == 0 && t->ultimo && !final) r = -1;
    if (r == 0) {
        t->largo = e.pos;
        if (t->largo >= 32768) {
            t->cola16 = malloc(32768u * sizeof *t->cola16);
            if (!t->cola16) {
                r = -1;
            } else {
                memcpy(t->cola16, e.out - 32768, 32768u * sizeof *t->cola16);
            }
        }
    }
    free(anillo16);
    free(d);
    return r;
}

// Decodifica un tramo completo; 0 si va bien.
static int decodificar_tramo(Tramo *t) {
    Decod *d;
    uint8_t *anillo = NULL;
    Lector l;
    int final = 0;
    int r;
    // Los tramos interiores del pase 1 resuelven la ventana simbólicamente.
    // El primero (inicio_bits == 0) y el último (nadie lee su cola) siguen en
    // el anillo uint8_t rápido.
    if (t->fase == 1 && t->inicio_bits != 0 && !t->ultimo) return decodificar_tramo_u16(t);
    d = calloc(1, sizeof *d);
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
    }
    r = decodificar(d, &l, t->fin_bits, t->ultimo, &final, 0);
    if (r == 0 && t->ultimo && !final) r = -1;
    if (r == 0) {
        t->largo = d->s.pos;
        if (t->fase == 3 && d->s.consumir && d->s.anillo_usado) {
            d->s.consumir(d->s.consumir_ctx, anillo + 32768, d->s.anillo_usado,
                          d->s.base + d->s.pos - d->s.anillo_usado);
        }
        // La cola solo se escribe en el pase 1: en el pase 2 queda de solo
        // lectura (cero carreras TSan).
        if (t->fase == 1) {
            if (t->largo >= 32768) {
                memcpy(t->cola, anillo + d->s.anillo_usado, 32768);
            } else if (!t->ultimo) {
                r = -1;  // sin material para la ventana del tramo siguiente
            }
        }
        // El adler esperado lo escribe solo el tramo último. En el pase 2 ya lo
        // dejó exacto el pase 1, pero el respaldo secuencial directo (fase 3,
        // un solo tramo) también lo necesita.
        if (r == 0 && (t->fase == 1 || t->fase == 3) && t->ultimo) {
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
        } else if (t->fase == 2) {
            t->adler = adler32_bloque(1, t->dst + t->base, (size_t)t->largo);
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

// Filtro barato de una cabecera de bloque dinámico: tamaños en rango y tabla
// de longitudes del alfabeto de códigos completa (Kraft exacto).
static int cabecera_dinamica_valida(Lector lc) {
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
    return resto == 0;
}

// Valida a profundidad 1 que en 'bitpos' empiece un bloque DEFLATE: cabecera
// coherente y, si es dinámico, tablas completas. Sirve para confirmar que un
// EOB es de verdad el final de un bloque y no un falso positivo.
static int validar_bloque_siguiente(const uint8_t *src, size_t n, uint64_t bitpos,
                                    Decod *rascunho) {
    uint64_t tope = (uint64_t)n * 8;
    Lector l;
    int bfinal, tipo;
    if (bitpos >= tope) return 0;
    lector_en(&l, src, n, bitpos);
    bfinal = leer_bits(&l, 1);
    tipo = leer_bits(&l, 2);
    if (bfinal < 0 || tipo < 0) return 0;
    if (tipo == 0) {
        int resto = l.nbits & 7;
        int len, nlen;
        uint64_t fin2;
        l.bits >>= resto;
        l.nbits -= resto;
        len = leer_bits(&l, 16);
        nlen = leer_bits(&l, 16);
        if (len < 0 || nlen < 0 || ((len ^ 0xffff) & 0xffff) != nlen) return 0;
        fin2 = lector_bitpos(&l) + (uint64_t)len * 8;
        return fin2 <= tope;
    }
    if (tipo == 1) return 1;  // tras el EOB limpio de un dinámico válido
    if (tipo == 2) {
        Lector lc = l;
        if (!cabecera_dinamica_valida(lc)) return 0;
        return bloque_dinamico(rascunho, &l) == 0;
    }
    return 0;
}

// Filtro rápido de un bloque fijo: con las tablas fijas ya construidas en
// 'rascunho', decodifica hasta 64 símbolos sobre una copia del lector sin tocar
// la salida (solo lleva la posición). Un bloque fijo legítimo corto acaba en
// EOB y se acepta al momento; unos bits aleatorios fallan en pocos símbolos,
// así que se evita decodificar 128 KB de basura por cada candidato falso.
static int validar_fijo_prefijo(Decod *rascunho, Lector l) {
    uint64_t pos = 0;
    int k;
    for (k = 0; k < 64; k++) {
        int sim, ds;
        unsigned largo, dist;
        int ex;
        if (huff_simbolo(&rascunho->lit, &l, &sim)) return 0;
        if (sim < 256) {
            pos++;
            continue;
        }
        if (sim == 256) return 1;
        if (sim > 285) return 0;
        largo = LARGO_BASE[sim - 257];
        ex = LARGO_EXTRA[sim - 257];
        if (ex) {
            int v = leer_bits(&l, ex);
            if (v < 0) return 0;
            largo += (unsigned)v;
        }
        if (huff_simbolo(&rascunho->dist, &l, &ds)) return 0;
        if (ds > 29) return 0;
        dist = DIST_BASE[ds];
        ex = DIST_EXTRA[ds];
        if (ex) {
            int v = leer_bits(&l, ex);
            if (v < 0) return 0;
            dist += (unsigned)v;
        }
        if ((uint64_t)dist > pos + 32768u) return 0;
        pos += largo;
    }
    return 1;
}

// Comprueba si en el bit 'bitpos' empieza un bloque. Los almacenados y los
// dinámicos se validan por su cabecera; los fijos, solo con 'profundo'
// (decodificando el bloque entero). Tras un almacenado se comprueba también
// el bloque siguiente.
static int validar_en(const uint8_t *src, size_t n, uint64_t bitpos, int profundo, Decod *rascunho,
                      uint8_t *anillo_val) {
    int vueltas = 0;
    for (;;) {
        size_t by = (size_t)(bitpos >> 3);
        int r = (int)(bitpos & 7);
        uint32_t v;
        int tipo, bfinal;
        Lector l;
        if (by + 4 > n) return 0;
        v = (uint32_t)src[by] | ((uint32_t)src[by + 1] << 8) |
            ((uint32_t)src[by + 2] << 16) | ((uint32_t)src[by + 3] << 24);
        tipo = (int)((v >> (r + 1)) & 3u);
        if (tipo == 3) return 0;
        if (tipo == 1 && !profundo) return 0;
        lector_en(&l, src, n, bitpos);
        bfinal = leer_bits(&l, 1);
        if (bfinal < 0 || leer_bits(&l, 2) < 0) return 0;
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
            Lector lc = l;
            if (!cabecera_dinamica_valida(lc)) return 0;
            if (bloque_dinamico(rascunho, &l)) return 0;
            if (!profundo) {
                // Decodifica el bloque dinámico entero hasta su EOB: así un
                // EOB falso dentro del payload no se toma por frontera. El
                // anillo es reutilizable (no 96 KB de pila por hilo).
                int br;
                uint64_t fin;
                rascunho->s.anillo = anillo_val;
                rascunho->s.anillo_cap = 65536;
                rascunho->s.anillo_usado = 0;
                rascunho->s.pos = 0;
                rascunho->s.limite = ((uint64_t)512) << 10;
                rascunho->s.ventana = 1;
                br = bloque_datos(rascunho, &l);
                fin = lector_bitpos(&l);
                rascunho->s.anillo = NULL;
                // Tras un wrap la ventana [0..32767] ya no son ceros: se
                // vuelve a limpiar (si pos == anillo_usado, no hubo wrap).
                if (rascunho->s.pos > rascunho->s.anillo_usado) memset(anillo_val, 0, 32768u);
                if (br != 0) return 0;  // no llegó al EOB sin error de símbolo
                if (bfinal) {
                    // Fin del stream DEFLATE: solo queda padding y el adler32.
                    uint64_t tope = (uint64_t)n * 8;
                    if (fin > tope || tope - fin > 40) return 0;
                    return 1;
                }
                return validar_bloque_siguiente(src, n, fin, rascunho);
            }
        } else {
            huff_fijos(rascunho);
            // Antes de decodificar 128 KB, descarta con 64 símbolos los
            // candidatos falsos (fijo con bits aleatorios).
            if (profundo && !validar_fijo_prefijo(rascunho, l)) return 0;
        }
        if (!profundo) return 1;
        {
            uint64_t fin;
            int ok;
            rascunho->s.anillo = anillo_val;
            rascunho->s.anillo_cap = 65536;
            rascunho->s.anillo_usado = 0;
            rascunho->s.pos = 0;
            rascunho->s.limite = 131072u;  // 128 KB bastan para validar una cabecera
            rascunho->s.ventana = 1;
            ok = bloque_datos(rascunho, &l) == 0;
            rascunho->s.anillo = NULL;
            if (rascunho->s.pos > rascunho->s.anillo_usado) memset(anillo_val, 0, 32768u);
            if (!ok) return 0;
            fin = lector_bitpos(&l);
            if (fin == (uint64_t)n * 8) return 1;
            return validar_en(src, n, fin, 0, rascunho, anillo_val);
        }
    }
}

// Kraft de la tabla de longitudes de códigos (CL) en 'bitpos'. 1 si cuadra.
// Portado de BoquitaPDF (MIT, AlekJulM, src/pgb_deflate.c): su fast_cl_kraft_ok.
// Ver CREDITOS.md.
static int fast_cl_kraft_ok(const uint8_t *src, size_t n, uint64_t bitpos) {
    size_t off;
    int sh, nbits;
    uint64_t bits;
    unsigned hlit, hdist, hclen, ncl, i;
    unsigned kraft = 0, nonzero = 0;

    if ((size_t)((bitpos + 3u) >> 3) + 8u > n) return 0;
    off = (size_t)((bitpos + 3u) >> 3);
    sh = (int)((bitpos + 3u) & 7u);
    bits = cargar64_le(src + off) >> sh;
    nbits = 64 - sh;
    off += 8;

    hlit = (unsigned)(bits & 31u);
    hdist = (unsigned)((bits >> 5) & 31u);
    hclen = (unsigned)((bits >> 10) & 15u);
    bits >>= 14;
    nbits -= 14;
    if (hlit + 257u > 286u || hdist + 1u > 30u) return 0;
    ncl = hclen + 4u;

    for (i = 0; i < ncl; i++) {
        unsigned l;
        if (nbits < 3) {
            if (off + 8u <= n) {
                unsigned k = (unsigned)(64 - nbits) >> 3;
                bits |= cargar64_le(src + off) << nbits;
                off += k;
                nbits += (int)(k * 8);
            } else {
                while (nbits < 3 && off < n) {
                    bits |= (uint64_t)src[off++] << nbits;
                    nbits += 8;
                }
                if (nbits < 3) return 0;
            }
        }
        l = (unsigned)(bits & 7u);
        bits >>= 3;
        nbits -= 3;
        if (l) {
            nonzero++;
            kraft += 128u >> l;
            if (kraft > 128u) return 0;
        }
    }
    return kraft == 128u || (nonzero == 1u && kraft == 64u);
}

// Verificador a nivel de símbolo: solo lleva 'pos', sin escribir salida.
static int verificar_bloque_dinamico(Decod *d, Lector *l, size_t min_bytes, const uint8_t *src,
                                     size_t n, int bfinal) {
    uint64_t pos = 0;
    uint64_t tope = (uint64_t)n * 8u;
    for (;;) {
        int sim, ds, ex, v;
        unsigned largo, dist;
        if (huff_simbolo(&d->lit, l, &sim)) return 0;
        if (sim < 256) {
            pos++;
        } else if (sim == 256) {
            uint64_t fin = lector_bitpos(l);
            if (bfinal) {
                if (fin > tope || tope - fin > 40u) return 0;
                return 1;
            }
            return validar_bloque_siguiente(src, n, fin, d);
        } else {
            if (sim > 285) return 0;
            largo = LARGO_BASE[sim - 257];
            ex = LARGO_EXTRA[sim - 257];
            if (ex) {
                v = leer_bits(l, ex);
                if (v < 0) return 0;
                largo += (unsigned)v;
            }
            if (huff_simbolo(&d->dist, l, &ds)) return 0;
            if (ds > 29) return 0;
            dist = DIST_BASE[ds];
            ex = DIST_EXTRA[ds];
            if (ex) {
                v = leer_bits(l, ex);
                if (v < 0) return 0;
                dist += (unsigned)v;
            }
            if ((uint64_t)dist > pos + 32768u) return 0;
            pos += largo;
        }
        if (pos >= (uint64_t)min_bytes) return 1;
    }
}

// Portado de BoquitaPDF (MIT, AlekJulM, src/pgb_deflate.c): su
// verify_block_candidate. Ver CREDITOS.md.
static int validar_dinamico_rapido(const uint8_t *src, size_t n, uint64_t bitpos, Decod *rascunho) {
    Lector l, lc;
    int bfinal, btype;
    if (bitpos + 3u > (uint64_t)n * 8u) return 0;
    lector_en(&l, src, n, bitpos);
    bfinal = leer_bits(&l, 1);
    btype = leer_bits(&l, 2);
    if (bfinal < 0 || btype != 2) return 0;
    lc = l;
    if (!cabecera_dinamica_valida(lc)) return 0;
    if (bloque_dinamico(rascunho, &l)) return 0;
    return verificar_bloque_dinamico(rascunho, &l, 512, src, n, bfinal);
}

// Busca BFINAL=0, BTYPE=2 (patrón 100b) de 48 en 48 bits. El patrón SWAR
// (`(~w) & (~(w >> 1)) & (w >> 2)`) es de BoquitaPDF (MIT, AlekJulM,
// src/pgb_deflate.c): su búsqueda simultánea de 48 posiciones. Ver CREDITOS.md.
static int buscar_dinamico_swar(const uint8_t *src, size_t n, uint64_t ini_bit, uint64_t max_bit,
                                uint64_t *hallada, Decod *rascunho) {
    uint64_t lim = (uint64_t)n * 8u > 128u ? (uint64_t)n * 8u - 128u : 0u;
    uint64_t b = ini_bit;
    if (max_bit > lim) max_bit = lim;
    if (b >= max_bit) return 0;
    while (b + 64u <= max_bit) {
        uint64_t w, cand;
        if ((size_t)(b >> 3) + 8u > n) break;
        w = cargar64_le(src + (size_t)(b >> 3)) >> (int)(b & 7u);
        cand = (~w) & (~(w >> 1)) & (w >> 2) & 0xFFFFFFFFFFFFULL;
        while (cand) {
            int k = __builtin_ctzll(cand);
            uint64_t cb;
            cand &= cand - 1ULL;
            cb = b + (uint64_t)k;
            if (cb >= max_bit) continue;
            if (fast_cl_kraft_ok(src, n, cb) && validar_dinamico_rapido(src, n, cb, rascunho)) {
                *hallada = cb;
                return 1;
            }
        }
        b += 48u;
    }
    for (; b < max_bit; b++) {
        size_t by = (size_t)(b >> 3);
        int r, tipo, bfinal;
        uint32_t v;
        if (by + 4u > n) break;
        v = (uint32_t)src[by] | ((uint32_t)src[by + 1] << 8) | ((uint32_t)src[by + 2] << 16) |
            ((uint32_t)src[by + 3] << 24);
        r = (int)(b & 7u);
        bfinal = (int)((v >> r) & 1u);
        tipo = (int)((v >> (r + 1)) & 3u);
        if (bfinal != 0 || tipo != 2) continue;
        if (fast_cl_kraft_ok(src, n, b) && validar_dinamico_rapido(src, n, b, rascunho)) {
            *hallada = b;
            return 1;
        }
    }
    return 0;
}

// Busca una frontera de bloque en bits cerca de 'objetivo', sin bajar de
// 'minimo'. Primero dinámicos por SWAR; si no hay, almacenados y fijos.
// 'maximo' != 0 fija el extremo superior de búsqueda (en lugar de objetivo+MARGEN).
static int buscar_frontera(const uint8_t *src, size_t n, uint64_t minimo, uint64_t objetivo,
                           uint64_t maximo, uint64_t *hallada, Decod *rascunho, uint8_t *anillo_val) {
    uint64_t tope = (uint64_t)n * 8;
    uint64_t fin, b;
    if (objetivo > tope) objetivo = tope;
    if (maximo) {
        fin = maximo;
    } else {
        fin = objetivo + MARGEN_BITS;
        if (fin < objetivo) fin = tope;
    }
    if (fin > tope) fin = tope;
    if (objetivo < fin && buscar_dinamico_swar(src, n, objetivo, fin, hallada, rascunho))
        return 1;
    if (minimo < objetivo && buscar_dinamico_swar(src, n, minimo, objetivo, hallada, rascunho))
        return 1;
    // Solo si no hay bloque dinámico: almacenados (tipo 0) y fijos (tipo 1).
    for (b = objetivo; b < fin; b++) {
        size_t by = (size_t)(b >> 3);
        if (by + 4 <= n) {
            int r = (int)(b & 7);
            uint32_t v = (uint32_t)src[by] | ((uint32_t)src[by + 1] << 8) |
                         ((uint32_t)src[by + 2] << 16) | ((uint32_t)src[by + 3] << 24);
            int tipo = (int)((v >> (r + 1)) & 3u);
            if (tipo != 0) continue;
        }
        if (validar_en(src, n, b, 0, rascunho, anillo_val)) {
            *hallada = b;
            return 1;
        }
    }
    for (b = objetivo; b-- > minimo;) {
        size_t by = (size_t)(b >> 3);
        if (by + 4 <= n) {
            int r = (int)(b & 7);
            uint32_t v = (uint32_t)src[by] | ((uint32_t)src[by + 1] << 8) |
                         ((uint32_t)src[by + 2] << 16) | ((uint32_t)src[by + 3] << 24);
            int tipo = (int)((v >> (r + 1)) & 3u);
            if (tipo != 0) continue;
        }
        if (validar_en(src, n, b, 0, rascunho, anillo_val)) {
            *hallada = b;
            return 1;
        }
    }
    {
        int intentos_fijo = 0;
        for (b = objetivo; b < fin; b++) {
            size_t by = (size_t)(b >> 3);
            if (by + 4 <= n) {
                int r = (int)(b & 7);
                uint32_t v = (uint32_t)src[by] | ((uint32_t)src[by + 1] << 8) |
                             ((uint32_t)src[by + 2] << 16) | ((uint32_t)src[by + 3] << 24);
                int tipo = (int)((v >> (r + 1)) & 3u);
                if (tipo == 3 || tipo == 2 || tipo == 0) continue;
                if (tipo == 1 && ++intentos_fijo > 64) break;
            }
            if (validar_en(src, n, b, 1, rascunho, anillo_val)) {
                *hallada = b;
                return 1;
            }
        }
        if (intentos_fijo > 64) return 0;
        for (b = objetivo; b-- > minimo;) {
            size_t by = (size_t)(b >> 3);
            if (by + 4 <= n) {
                int r = (int)(b & 7);
                uint32_t v = (uint32_t)src[by] | ((uint32_t)src[by + 1] << 8) |
                             ((uint32_t)src[by + 2] << 16) | ((uint32_t)src[by + 3] << 24);
                int tipo = (int)((v >> (r + 1)) & 3u);
                if (tipo == 3 || tipo == 2 || tipo == 0) continue;
                if (tipo == 1 && ++intentos_fijo > 64) break;
            }
            if (validar_en(src, n, b, 1, rascunho, anillo_val)) {
                *hallada = b;
                return 1;
            }
        }
    }
    return 0;
}

// Un punto de corte a buscar en su hilo.
typedef struct {
    const uint8_t *src;
    size_t n;
    uint64_t minimo;
    uint64_t objetivo;
    uint64_t maximo;
    uint64_t hallada;
    int ok;
    Decod *dec_reuso;
    uint8_t *val_reuso;
} Busqueda;

// Reinicia solo la cabecera de un Decod reutilizado sin tocar mem_lit/mem_dist.
static inline void decod_reiniciar(Decod *d) {
    memset(&d->s, 0, sizeof d->s);
    memset(&d->lit, 0, sizeof d->lit);
    memset(&d->dist, 0, sizeof d->dist);
    memset(&d->cl, 0, sizeof d->cl);
    d->fijos = 0;
    d->nmarcas = 0;
    d->marcas_llenas = 0;
}

// Cada hilo lleva su propio Decod: no comparte estado con los demás.
static void *trabajo_busqueda(void *arg) {
    Busqueda *b = arg;
    if (!b->src) {
        b->ok = 0;
        return NULL;
    }
    Decod *rascunho = b->dec_reuso ? b->dec_reuso : calloc(1, sizeof *rascunho);
    uint8_t *anillo_val = b->val_reuso ? b->val_reuso : malloc(32768u + 65536u);
    if (!rascunho || !anillo_val) {
        if (!b->dec_reuso) free(rascunho);
        if (!b->val_reuso) free(anillo_val);
        b->ok = 0;
        return NULL;
    }
    if (b->dec_reuso) decod_reiniciar(rascunho);
    memset(anillo_val, 0, 32768u);
    b->ok = buscar_frontera(b->src, b->n, b->minimo, b->objetivo, b->maximo, &b->hallada, rascunho,
                            anillo_val);
    if (!b->val_reuso) free(anillo_val);
    if (!b->dec_reuso) free(rascunho);
    return NULL;
}

// Calcula las fronteras de corte con un hilo por punto de corte y las filtra
// en orden: cada una debe separarse de la aceptada anterior. Devuelve el
// número de tramos resultante (>= 1) o 0 si conviene hacerlo en serie.
static size_t fronteras_en_paralelo(const uint8_t *src, size_t n, size_t nt, size_t hilos,
                                    uint64_t *fronteras) {
    pthread_t *ids;
    Busqueda *bq;
    size_t k, lanzados = 0, ac;
    uint64_t prev;
    int fallo = 0;
    if (nt < 3 || hilos < 2) return 0;
    ids = calloc(nt, sizeof *ids);
    bq = calloc(nt, sizeof *bq);
    if (!ids || !bq) {
        free(ids);
        free(bq);
        return 0;
    }
    for (k = 1; k < nt; k++) {
        uint64_t obj = ((uint64_t)n * 8) * k / nt;
        uint64_t min = obj > MARGEN_BITS ? obj - MARGEN_BITS : SEPARACION_MIN;
        if (k >= 2) {
            uint64_t prev_obj = ((uint64_t)n * 8) * (k - 1) / nt;
            if (prev_obj + SEPARACION_MIN > min) min = prev_obj + SEPARACION_MIN;
        }
        bq[k].src = src;
        bq[k].n = n;
        bq[k].minimo = min;
        bq[k].objetivo = obj;
        if (pthread_create(&ids[k], NULL, trabajo_busqueda, &bq[k])) {
            fallo = 1;
            break;
        }
        lanzados++;
    }
    for (k = 1; k <= lanzados; k++) pthread_join(ids[k], NULL);
    free(ids);
    if (fallo) {
        free(bq);
        return 0;
    }
    prev = 0;
    ac = 1;
    for (k = 1; k < nt; k++) {
        uint64_t h = bq[k].hallada;
        if (bq[k].ok && h >= prev + SEPARACION_MIN) {
            fronteras[ac] = h;
            prev = h;
            ac++;
        }
    }
    free(bq);
    return ac;
}

// Segundos del reloj monótono, solo para la traza de diagnóstico.
static double ahora_seg(void) {
    struct timespec ts = {0, 0};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static ptrdiff_t inflar_paralelo_ondas(const uint8_t *p, size_t m, uint8_t *dst, size_t cap,
                                       int crudo, int hilos);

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
    int traza = 0;
    const char *fb_razon = "ok";
    size_t redec = 0;
    double t0 = 0.0, t_front = 0.0, t_p1 = 0.0, t_p2 = 0.0;

    if (!crudo && cabecera_zlib(&p, &m)) {
        return -1;
    }
    if (hilos <= 1 || m < (((size_t)4) << 20) || cap == 0) return inflar(src, n, dst, cap, crudo);

    {
        ptrdiff_t ro = inflar_paralelo_ondas(p, m, dst, cap, crudo, hilos);
        if (ro >= 0) return ro;
    }

    traza = m >= (((size_t)4) << 20) && getenv("ANACLETO_TRAZA") != NULL;
    if (traza) t0 = ahora_seg();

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
    if (!fronteras || !tramos || !ids || !rascunho) {
        fb_razon = "alloc";
        goto salir;
    }

    {
        size_t ntp = fronteras_en_paralelo(p, m, nt, hilos_ef, fronteras);
        if (ntp >= 2) {
            nt = ntp;
        } else {
            // En serie: cada frontera depende de la anterior aceptada.
            uint8_t *anillo_val = malloc(32768u + 65536u);
            if (!anillo_val) {
                k = 1;
            } else {
                memset(anillo_val, 0, 32768u);
                for (k = 1; k < nt; k++) {
                    uint64_t objetivo_bits = ((uint64_t)m * 8) * k / nt;
                    uint64_t minimo = fronteras[k - 1] + SEPARACION_MIN;
                    uint64_t hallada = 0;
                    if (minimo >= (uint64_t)m * 8) break;
                    if (objetivo_bits < minimo) objetivo_bits = minimo;
                    if (!buscar_frontera(p, m, minimo, objetivo_bits, 0, &hallada, rascunho, anillo_val))
                        break;
                    fronteras[k] = hallada;
                }
                free(anillo_val);
            }
            nt = k;
        }
    }
    if (traza) {
        t_front = ahora_seg() - t0;
        t0 = ahora_seg();
    }
    if (nt < 2) {
        fb_razon = "front";
        goto salir;
    }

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
    if (lanzar_y_esperar(tramos, ids, nt)) {
        fb_razon = "p1_launch";
        goto salir;
    }
    for (k = 0; k < nt; k++)
        if (tramos[k].fallo) {
            fb_razon = "p1_fallo";
            goto salir;
        }
    for (k = 0; k + 1 < nt; k++)
        if (tramos[k].largo < 32768) {
            fb_razon = "p1_corto";
            goto salir;
        }

    {
        uint64_t base = 0;
        for (k = 0; k < nt; k++) {
            tramos[k].base = base;
            tramos[k].largo1 = tramos[k].largo;
            if (base > cap || tramos[k].largo > cap - base) {
                fb_razon = "p1_tam";
                goto salir;
            }
            base += tramos[k].largo;
        }
        total = base;
    }

    // Las colas interiores del pase 1 vienen con índices simbólicos: se
    // resuelven en serie contra la cola exacta del tramo anterior (k-1 ya
    // resuelto). La cola 0 es exacta y la del último no la lee nadie.
    for (k = 1; k + 1 < nt; k++) {
        const uint8_t *prev = tramos[k - 1].cola;
        const uint16_t *c16 = tramos[k].cola16;
        uint8_t *dst_cola = tramos[k].cola;
        size_t i;
        if (!c16) {
            fb_razon = "p1_cola";
            goto salir;
        }
        for (i = 0; i < 32768u; i++) {
            uint16_t v = c16[i];
            dst_cola[i] = (v & 0x8000u) ? prev[v & 0x7FFFu] : (uint8_t)v;
        }
        free(tramos[k].cola16);
        tramos[k].cola16 = NULL;
    }
    if (traza) {
        t_p1 = ahora_seg() - t0;
        t0 = ahora_seg();
    }

    for (k = 0; k < nt; k++) {
        Tramo *t = &tramos[k];
        t->fase = 2;
        t->fallo = 0;
        // ventana exacta: la cola ya resuelta del tramo anterior, solo lectura
        t->ventana = k ? tramos[k - 1].cola : NULL;
    }
    if (lanzar_y_esperar(tramos, ids, nt)) {
        fb_razon = "p2_launch";
        goto salir;
    }
    for (k = 0; k < nt; k++)
        if (tramos[k].fallo || tramos[k].largo != tramos[k].largo1) {
            fb_razon = "p2_tramo";
            goto salir;
        }
    if (traza) t_p2 = ahora_seg() - t0;

    for (k = 0; k < nt; k++) {
        adler = adler32_combinar(adler, tramos[k].adler, tramos[k].largo);
    }
    if (!crudo && adler != tramos[nt - 1].adler_esperado) {
        fb_razon = "adler";
        goto salir;
    }
    r = (ptrdiff_t)total;

salir:
    if (tramos) {
        size_t j;
        for (j = 0; j < nt; j++) {
            free(tramos[j].marcas);
            free(tramos[j].cola16);
        }
    }
    free(tramos);
    free(fronteras);
    free(ids);
    free(rascunho);
    if (traza)
        fprintf(stderr, "inflar_par: nt=%zu front=%.3fs p1=%.3fs p2=%.3fs redec=%zu fb=%d(%s)\n",
                nt, t_front, t_p1, t_p2, redec, r < 0 ? 1 : 0, fb_razon);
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
    const int64_t *dx_end;  // fin exclusivo (en x origen) de cada caja dx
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
    const int64_t *dx_end = rt->dx_end;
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

    // Bucle rápido por píxeles completos RGB. Fusiona rachas de píxeles que
    // caen en la misma caja destino (~46 seguidos en el gigapixel): acumula en
    // registros y hace un solo read-modify-write por racha. La suma es la
    // misma, en otro orden, así que el resultado es idéntico bit a bit.
    // dx_end[dx] da el fin de la caja en x origen, así que dentro de una racha
    // no hay ramas ni búsquedas en la LUT.
    while (i + 3 <= n && sy < rt->src_h) {
        int dy = dy_lut[sy] - dy0;
        uint32_t *fila_acc = rt->acc + (size_t)dy * (size_t)dst_w * 3u;
        size_t px_fila = (size_t)(rt->src_w - sx);
        size_t px_buf = (n - i) / 3u;
        size_t m = px_fila < px_buf ? px_fila : px_buf;
        while (m > 0) {
            int dx = dx_lut[sx];
            int64_t fin_sx = dx_end[dx];
            size_t run = (fin_sx > sx) ? (size_t)(fin_sx - sx) : 1u;
            uint32_t ar = 0, ag = 0, ab = 0;
            uint32_t *p;
            if (run > m) run = m;
            {
                size_t k = 0;
#if defined(ANACLETO_NEON) && defined(__aarch64__)
                while (k + 16 <= run) {
                    size_t lim = k + 16384u;
                    if (lim > run) lim = run;
                    uint32x4_t vr = vdupq_n_u32(0);
                    uint32x4_t vg = vdupq_n_u32(0);
                    uint32x4_t vb = vdupq_n_u32(0);
                    for (; k + 16 <= lim; k += 16, i += 48) {
                        uint8x16x3_t px = vld3q_u8(buf + i);
                        vr = vpadalq_u16(vr, vpaddlq_u8(px.val[0]));
                        vg = vpadalq_u16(vg, vpaddlq_u8(px.val[1]));
                        vb = vpadalq_u16(vb, vpaddlq_u8(px.val[2]));
                    }
                    ar += vaddvq_u32(vr);
                    ag += vaddvq_u32(vg);
                    ab += vaddvq_u32(vb);
                }
#endif
                for (; k + 4 <= run; k += 4, i += 12) {
                    ar += (uint32_t)buf[i] + buf[i + 3] + buf[i + 6] + buf[i + 9];
                    ag += (uint32_t)buf[i + 1] + buf[i + 4] + buf[i + 7] + buf[i + 10];
                    ab += (uint32_t)buf[i + 2] + buf[i + 5] + buf[i + 8] + buf[i + 11];
                }
                for (; k < run; k++, i += 3) {
                    ar += buf[i];
                    ag += buf[i + 1];
                    ab += buf[i + 2];
                }
            }
            p = fila_acc + (size_t)dx * 3u;
            p[0] += ar;
            p[1] += ag;
            p[2] += ab;
            sx += (int64_t)run;
            m -= run;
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

// ------------------------------------------------ oleadas de un solo pase (RGB8)

#define ONDA_HILOS_MAX 16
#define ONDA_TROZO (((size_t)3) << 19)          // ~1,5 MiB comprimidos por tramo
#define ONDA_SIM_TOPE (((size_t)64) << 20)      // tope 64 MiB de salida uint16 por tramo
#define ONDA_EXACTO_TOPE (((size_t)128) << 20)  // tope 128 MiB por tramo exacto (bloques gigantes)
#define ONDA_MIN_STREAM (((size_t)8) << 20)

typedef struct {
    uint8_t *p;
    size_t n, cap;
    size_t tope;
    int fallo;
} Recolector;

static void recolectar_bytes(void *ctx, const uint8_t *buf, size_t n, uint64_t abs_pos) {
    Recolector *r = ctx;
    (void)abs_pos;
    if (r->fallo || n == 0) return;
    if (n > ((size_t)-1) - r->n) {
        r->fallo = 1;
        return;
    }
    if (r->tope && (n > r->tope || r->n > r->tope - n)) {
        r->fallo = 1;
        return;
    }
    if (r->n + n > r->cap) {
        size_t nc = r->cap ? r->cap : (((size_t)4) << 20);
        uint8_t *np;
        if (r->tope && nc > r->tope) nc = r->tope;
        while (nc < r->n + n) {
            if (nc > ((size_t)-1) / 2u) {
                nc = r->n + n;
                break;
            }
            nc *= 2u;
        }
        if (r->tope && nc > r->tope) nc = r->tope;
        np = realloc(r->p, nc);
        if (!np) {
            r->fallo = 1;
            return;
        }
        r->p = np;
        r->cap = nc;
    }
    memcpy(r->p + r->n, buf, n);
    r->n += n;
}

typedef struct {
    const uint8_t *src;
    size_t n;
    uint64_t inicio_bits;
    uint64_t fin_bits;
    uint64_t fin_real;
    uint64_t largo;
    uint64_t cap;
    int ultimo;
    int crudo;
    int especulativo;
    int tiene_ventana;
    int fallo;
    int tope;
    int final_visto;
    const uint8_t *ventana;
    uint8_t *bytes;
    uint16_t *anillo16;
    size_t pre_len;
    size_t clean_len;
    uint32_t adler;
    uint32_t adler_esperado;
    Decod *dec_reuso;
    uint8_t *anillo_reuso;
} TrozoOnda;

static void trozo_onda_liberar(TrozoOnda *t) {
    free(t->bytes);
    free(t->anillo16);
    t->bytes = NULL;
    t->anillo16 = NULL;
    t->pre_len = 0;
    t->clean_len = 0;
}

// 1 si los últimos 32768 uint16_t de 'p' no tienen el bit simbólico 0x8000.
static int pre_cola_limpia(const uint16_t *p) {
    size_t fin = 32768u;
    while (fin > 0) {
        size_t n = fin >= 256u ? 256u : fin;
        const uint16_t *c = p + (fin - n);
        uint16_t orv = 0;
        size_t i = 0;
#if defined(__ARM_NEON) && defined(__aarch64__)
        {
            uint16x8_t acc = vdupq_n_u16(0);
            for (; i + 8u <= n; i += 8u)
                acc = vorrq_u16(acc, vld1q_u16(c + i));
            orv = vmaxvq_u16(acc);
        }
#endif
        for (; i < n; i++) orv = (uint16_t)(orv | c[i]);
        if ((orv & 0x8000u) != 0) return 0;
        fin -= n;
    }
    return 1;
}

// Suelta páginas ya consumidas del mmap. Solo Apple, solo streams >= 64 MiB
// (los tests usan búferes de montón más pequeños) y solo el interior alineado.
static void soltar_src_apple(const uint8_t *src, size_t n, size_t desde, size_t hasta) {
#if defined(__APPLE__)
    long psz;
    uintptr_t base, lim, a, b;
    if (n < (64u << 20) || hasta <= desde || !src) return;
    psz = sysconf(_SC_PAGESIZE);
    if (psz <= 0) return;
    base = (uintptr_t)src;
    lim = base + (uintptr_t)n;
    a = base + (uintptr_t)desde;
    b = base + (uintptr_t)hasta;
    if (a < base) a = base;
    if (b > lim) b = lim;
    a = (a + (uintptr_t)psz - 1u) & ~((uintptr_t)psz - 1u);
    b &= ~((uintptr_t)psz - 1u);
    if (a < base) a = base;
    if (b > lim) b = lim;
    if (b > a) (void)madvise((void *)a, (size_t)(b - a), MADV_DONTNEED);
#else
    (void)src;
    (void)n;
    (void)desde;
    (void)hasta;
#endif
}

static void ventana_avanzar(uint8_t *win, const uint8_t *datos, uint64_t n) {
    if (n >= 32768u) {
        memcpy(win, datos + (n - 32768u), 32768u);
    } else if (n > 0) {
        memmove(win, win + n, (size_t)(32768u - n));
        memcpy(win + (32768u - n), datos, (size_t)n);
    }
}

static int leer_adler_trailer(const uint8_t *src, size_t n, uint64_t fin_bits, int crudo,
                              uint32_t *esperado) {
    size_t by = (size_t)((fin_bits + 7u) / 8u);
    if (crudo) return by == n ? 0 : -1;
    if (by + 4u > n) return -1;
    *esperado = ((uint32_t)src[by] << 24) | ((uint32_t)src[by + 1] << 16) |
                ((uint32_t)src[by + 2] << 8) | src[by + 3];
    return 0;
}

// Decodifica un tramo con ventana exacta y recoge los bytes producidos.
static int decodificar_exacto_bytes(TrozoOnda *t) {
    Decod *d = t->dec_reuso ? t->dec_reuso : calloc(1, sizeof *d);
    uint8_t *anillo = t->anillo_reuso ? t->anillo_reuso : malloc(32768u + ANILLO_CAP);
    Recolector rec;
    Lector l;
    int final = 0;
    int r;
    if (!d || !anillo) {
        if (!t->dec_reuso) free(d);
        if (!t->anillo_reuso) free(anillo);
        return -1;
    }
    if (t->dec_reuso) decod_reiniciar(d);
    memset(&rec, 0, sizeof rec);
    rec.tope = ONDA_EXACTO_TOPE;
    if (t->tiene_ventana && t->ventana) memcpy(anillo, t->ventana, 32768u);
    else memset(anillo, 0, 32768u);
    d->s.anillo = anillo;
    d->s.anillo_cap = ANILLO_CAP;
    d->s.limite = (t->cap > (uint64_t)ONDA_EXACTO_TOPE) ? (uint64_t)ONDA_EXACTO_TOPE : t->cap;
    d->s.ventana = t->tiene_ventana;
    d->s.consumir = recolectar_bytes;
    d->s.consumir_ctx = &rec;
    lector_en(&l, t->src, t->n, t->inicio_bits);
    r = decodificar(d, &l, t->fin_bits, t->ultimo, &final, 1);
    if (r == 0 && t->ultimo && !final) r = -1;
    if (r == 0 && d->s.anillo_usado) {
        recolectar_bytes(&rec, anillo + 32768, d->s.anillo_usado,
                         d->s.pos - d->s.anillo_usado);
    }
    if (r == 0 && rec.fallo) r = -1;
    if (r == 0) {
        t->largo = d->s.pos;
        t->fin_real = lector_bitpos(&l);
        t->bytes = rec.p;
        rec.p = NULL;
        if (t->bytes == NULL && t->largo != 0) r = -1;
        if (t->largo != (uint64_t)rec.n && r == 0) r = -1;
        t->final_visto = final;
        t->pre_len = 0;
        t->clean_len = (size_t)t->largo;
        if (r == 0 && (t->ultimo || final) &&
            leer_adler_trailer(t->src, t->n, t->fin_real, t->crudo, &t->adler_esperado))
            r = -1;
    }
    free(rec.p);
    if (!t->anillo_reuso) free(anillo);
    if (!t->dec_reuso) free(d);
    return r;
}

// Decodifica un tramo especulativo: primero uint16_t simbólico y, en cuanto la
// cola de 32 KB queda limpia, el resto en uint8_t concreto.
static int decodificar_especulativo_u16(TrozoOnda *t) {
    Decod *d = t->dec_reuso ? t->dec_reuso : calloc(1, sizeof *d);
    uint16_t *anillo16 = NULL;
    uint8_t *anillo = NULL;
    EmisorU16 e = {0};
    Recolector rec;
    Lector l;
    int final = 0;
    int r = 0;
    int transicionado = 0;
    size_t i, cap0;
    size_t tope = ONDA_SIM_TOPE / sizeof(uint16_t);
    if (!d) return -1;
    if (t->dec_reuso) decod_reiniciar(d);
    memset(&rec, 0, sizeof rec);
    cap0 = 262144u;
    if (cap0 > tope) cap0 = tope;
    anillo16 = malloc((32768u + cap0) * sizeof *anillo16);
    if (!anillo16) {
        if (!t->dec_reuso) free(d);
        return -1;
    }
    for (i = 0; i < 32768u; i++) anillo16[i] = (uint16_t)(0x8000u | i);
    lector_en(&l, t->src, t->n, t->inicio_bits);
    emisor_u16_inicia(&e, anillo16, cap0, t->cap);
    e.tope = tope;

    for (;;) {
        uint64_t bp = lector_bitpos(&l);
        int bfinal, btype;
        if (t->fin_bits && bp >= t->fin_bits) {
            r = 0;
            break;
        }
        bfinal = leer_bits(&l, 1);
        btype = leer_bits(&l, 2);
        if (bfinal < 0 || btype < 0) {
            r = -1;
            break;
        }
        if (btype == 0) {
            if (bloque_almacenado_u16(&l, &e)) {
                r = -1;
                break;
            }
        } else if (btype == 1) {
            huff_fijos(d);
            if (bloque_datos_u16(d, &l, &e)) {
                r = -1;
                break;
            }
        } else if (btype == 2) {
            if (bloque_dinamico(d, &l)) {
                r = -1;
                break;
            }
            if (bloque_datos_u16(d, &l, &e)) {
                r = -1;
                break;
            }
        } else {
            r = -1;
            break;
        }
        if (e.pos > tope) {
            t->tope = 1;
            r = -1;
            break;
        }
        if (bfinal) {
            final = 1;
            break;
        }
        if (e.pos >= 32768u && pre_cola_limpia(e.out - 32768)) {
            transicionado = 1;
            break;
        }
    }

    if (r != 0) {
        free(e.anillo);
        if (!t->dec_reuso) free(d);
        return -1;
    }

    if (transicionado) {
        if (e.pos > t->cap) {
            free(e.anillo);
            if (!t->dec_reuso) free(d);
            return -1;
        }
        t->pre_len = (size_t)e.pos;
        t->anillo16 = e.anillo;
        e.anillo = NULL;
        anillo = t->anillo_reuso ? t->anillo_reuso : malloc(32768u + ANILLO_CAP);
        if (!anillo) {
            if (!t->dec_reuso) free(d);
            return -1;
        }
        for (i = 0; i < 32768u; i++)
            anillo[i] = (uint8_t)t->anillo16[32768u + t->pre_len - 32768u + i];
        memset(&d->s, 0, sizeof d->s);
        rec.tope = ONDA_EXACTO_TOPE;
        d->s.anillo = anillo;
        d->s.anillo_cap = ANILLO_CAP;
        d->s.ventana = 1;
        {
            uint64_t lim = t->cap - (uint64_t)t->pre_len;
            d->s.limite = lim > (uint64_t)ONDA_EXACTO_TOPE ? (uint64_t)ONDA_EXACTO_TOPE : lim;
        }
        d->s.consumir = recolectar_bytes;
        d->s.consumir_ctx = &rec;
        r = decodificar(d, &l, t->fin_bits, t->ultimo, &final, 1);
        if (r == 0 && d->s.anillo_usado) {
            recolectar_bytes(&rec, anillo + 32768, d->s.anillo_usado,
                             d->s.pos - d->s.anillo_usado);
        }
        if (!t->anillo_reuso) free(anillo);
        if (r == 0 && rec.fallo) r = -1;
        if (r == 0) {
            t->clean_len = rec.n;
            t->bytes = rec.p;
            rec.p = NULL;
            t->largo = (uint64_t)t->pre_len + (uint64_t)t->clean_len;
            t->fin_real = lector_bitpos(&l);
            t->final_visto = final;
            if (t->bytes == NULL && t->clean_len != 0) r = -1;
            if (t->largo != (uint64_t)t->pre_len + (uint64_t)rec.n) r = -1;
            if (t->ultimo && !final) r = -1;
            if (r == 0 && (t->ultimo || final) &&
                leer_adler_trailer(t->src, t->n, t->fin_real, t->crudo, &t->adler_esperado))
                r = -1;
        }
        free(rec.p);
        if (!t->dec_reuso) free(d);
        return r;
    }

    if (t->ultimo && !final) r = -1;
    if (r == 0) {
        t->pre_len = (size_t)e.pos;
        t->clean_len = 0;
        t->bytes = NULL;
        t->largo = e.pos;
        t->fin_real = lector_bitpos(&l);
        t->anillo16 = e.anillo;
        e.anillo = NULL;
        t->final_visto = final;
        if ((t->ultimo || final) &&
            leer_adler_trailer(t->src, t->n, t->fin_real, t->crudo, &t->adler_esperado))
            r = -1;
    }
    free(e.anillo);
    if (!t->dec_reuso) free(d);
    return r;
}

static void *trabajo_trozo_onda(void *arg) {
    TrozoOnda *t = arg;
    int r = t->especulativo ? decodificar_especulativo_u16(t) : decodificar_exacto_bytes(t);
    if (r) t->fallo = 1;
    return NULL;
}

// Resuelve un bloque de 32 símbolos uint16_t; camino rápido si ninguno es ventana.
static void resolver_u16_bloque(const uint16_t *sim, uint8_t *dst, size_t n, const uint8_t *win) {
    size_t i = 0;
    while (i + 32u <= n) {
        uint16_t orv = 0;
        const uint16_t *s = sim + i;
        uint8_t *d = dst + i;
        size_t k;
        for (k = 0; k < 32u; k += 4u)
            orv = (uint16_t)(orv | s[k] | s[k + 1u] | s[k + 2u] | s[k + 3u]);
        if ((orv & 0x8000u) == 0) {
            for (k = 0; k < 32u; k += 4u) {
                d[k] = (uint8_t)s[k];
                d[k + 1u] = (uint8_t)s[k + 1u];
                d[k + 2u] = (uint8_t)s[k + 2u];
                d[k + 3u] = (uint8_t)s[k + 3u];
            }
        } else {
            for (k = 0; k < 32u; k++) {
                uint16_t v = s[k];
                d[k] = (v & 0x8000u) ? win[v & 0x7FFFu] : (uint8_t)v;
            }
        }
        i += 32u;
    }
    for (; i < n; i++) {
        uint16_t v = sim[i];
        dst[i] = (v & 0x8000u) ? win[v & 0x7FFFu] : (uint8_t)v;
    }
}

typedef struct {
    TrozoOnda *t;
    ReductorTramo *rt;
    const uint8_t *win;
    uint64_t abs_pos;
    int fallo;
} ResolverOnda;

static void *trabajo_resolver_onda(void *arg) {
    ResolverOnda *w = arg;
    TrozoOnda *t = w->t;
    uint8_t buf[16384];
    uint64_t hecho = 0;
    w->fallo = 0;
    w->rt->adler = 1;
    if (t->largo == 0) return NULL;
    if (t->pre_len > 0) {
        const uint16_t *sim;
        if (!t->anillo16) {
            w->fallo = 1;
            return NULL;
        }
        sim = t->anillo16 + 32768;
        while (hecho < (uint64_t)t->pre_len) {
            size_t m = (size_t)((uint64_t)t->pre_len - hecho);
            if (m > sizeof buf) m = sizeof buf;
            resolver_u16_bloque(sim + hecho, buf, m, w->win);
            rgb8_consumir(w->rt, buf, m, w->abs_pos + hecho);
            hecho += m;
        }
        if (t->clean_len > 0) {
            if (!t->bytes) {
                w->fallo = 1;
                return NULL;
            }
            rgb8_consumir(w->rt, t->bytes, t->clean_len, w->abs_pos + (uint64_t)t->pre_len);
        }
        return NULL;
    }
    if (t->bytes) {
        rgb8_consumir(w->rt, t->bytes, (size_t)t->largo, w->abs_pos);
        return NULL;
    }
    if (!t->anillo16) {
        w->fallo = 1;
        return NULL;
    }
    {
        const uint16_t *sim = t->anillo16 + 32768;
        while (hecho < t->largo) {
            size_t m = (size_t)(t->largo - hecho);
            if (m > sizeof buf) m = sizeof buf;
            resolver_u16_bloque(sim + hecho, buf, m, w->win);
            rgb8_consumir(w->rt, buf, m, w->abs_pos + hecho);
            hecho += m;
        }
    }
    return NULL;
}

// Pool persistente local para inflar_rgb8_ondas(): evita crear y unir hilos
// en cada una de las 3 fases por oleada. Se mantiene autónomo respecto a hilos.c
// para que test_inflar siga enlazando sin dependencias.
typedef struct OndaPool OndaPool;
typedef struct {
    OndaPool *pool;
    int id;
} OndaTrabArg;

struct OndaPool {
    pthread_mutex_t mu;
    pthread_cond_t cv_ini;
    pthread_cond_t cv_fin;
    pthread_t hilos[ONDA_HILOS_MAX];
    OndaTrabArg args[ONDA_HILOS_MAX];
    int n_trab;
    int activos;
    int terminados;
    int cerrar;
    uint64_t gen;
    void *(*fn)(void *);
    uint8_t *base;
    size_t stride;
    int base_idx;
    int count;
    int iniciado;
};

static void *onda_pool_trabajador(void *arg) {
    OndaTrabArg *a = arg;
    OndaPool *p = a->pool;
    int id = a->id;
    uint64_t vista = 0;
#if defined(__APPLE__)
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    for (;;) {
        void *(*fn)(void *);
        uint8_t *base;
        size_t stride;
        int base_idx, count, paso;
        pthread_mutex_lock(&p->mu);
        while (!p->cerrar && p->gen == vista) pthread_cond_wait(&p->cv_ini, &p->mu);
        if (p->cerrar) {
            pthread_mutex_unlock(&p->mu);
            return NULL;
        }
        vista = p->gen;
        fn = p->fn;
        base = p->base;
        stride = p->stride;
        base_idx = p->base_idx;
        count = p->count;
        paso = p->n_trab + 1;
        pthread_mutex_unlock(&p->mu);

        if (id < count) {
            for (int k = id; k < count; k += paso)
                fn(base + (size_t)(base_idx + k) * stride);
            pthread_mutex_lock(&p->mu);
            if (++p->terminados == p->activos) pthread_cond_signal(&p->cv_fin);
            pthread_mutex_unlock(&p->mu);
        }
    }
}

static void onda_pool_inicia(OndaPool *p, int n_hilos) {
    memset(p, 0, sizeof *p);
    if (n_hilos < 2) return;
    if (n_hilos > ONDA_HILOS_MAX) n_hilos = ONDA_HILOS_MAX;
    if (pthread_mutex_init(&p->mu, NULL) != 0) return;
    if (pthread_cond_init(&p->cv_ini, NULL) != 0) {
        pthread_mutex_destroy(&p->mu);
        return;
    }
    if (pthread_cond_init(&p->cv_fin, NULL) != 0) {
        pthread_cond_destroy(&p->cv_ini);
        pthread_mutex_destroy(&p->mu);
        return;
    }
    p->iniciado = 1;
    int creados = 0;
    for (int i = 1; i < n_hilos; i++) {
        p->args[i - 1].pool = p;
        p->args[i - 1].id = i;
        if (pthread_create(&p->hilos[i - 1], NULL, onda_pool_trabajador, &p->args[i - 1]) != 0)
            break;
        creados++;
    }
    p->n_trab = creados;
}

static void onda_pool_ejecutar(OndaPool *p, void *(*fn)(void *), void *arr,
                               size_t stride, int base_idx, int count) {
    uint8_t *base = arr;
    if (count <= 0) return;
    if (!p || !p->iniciado || p->n_trab == 0 || count == 1) {
        for (int k = 0; k < count; k++)
            fn(base + (size_t)(base_idx + k) * stride);
        return;
    }
    int activos = count - 1;
    if (activos > p->n_trab) activos = p->n_trab;
    int paso = p->n_trab + 1;

    pthread_mutex_lock(&p->mu);
    p->fn = fn;
    p->base = base;
    p->stride = stride;
    p->base_idx = base_idx;
    p->count = count;
    p->activos = activos;
    p->terminados = 0;
    p->gen++;
    pthread_cond_broadcast(&p->cv_ini);
    pthread_mutex_unlock(&p->mu);

    for (int k = 0; k < count; k += paso)
        fn(base + (size_t)(base_idx + k) * stride);

    pthread_mutex_lock(&p->mu);
    while (p->terminados < p->activos) pthread_cond_wait(&p->cv_fin, &p->mu);
    pthread_mutex_unlock(&p->mu);
}

static void onda_pool_destruir(OndaPool *p) {
    if (!p || !p->iniciado) return;
    pthread_mutex_lock(&p->mu);
    p->cerrar = 1;
    pthread_cond_broadcast(&p->cv_ini);
    pthread_mutex_unlock(&p->mu);
    for (int i = 0; i < p->n_trab; i++) pthread_join(p->hilos[i], NULL);
    pthread_cond_destroy(&p->cv_fin);
    pthread_cond_destroy(&p->cv_ini);
    pthread_mutex_destroy(&p->mu);
    p->iniciado = 0;
    p->n_trab = 0;
}

// Busca nc-1 fronteras interiores y, si buscar_fin, el final de oleada en el
// mismo pool persistente. Devuelve cuántas fronteras hay (incluyendo bit_ini) o 0.
static size_t fronteras_onda(OndaPool *pool, Decod *dec_pool[ONDA_HILOS_MAX + 1],
                             uint8_t *val_pool[ONDA_HILOS_MAX + 1], const uint8_t *src,
                             size_t n, uint64_t bit_ini, uint64_t bit_fin, size_t nc,
                             uint64_t *fronteras, int buscar_fin, uint64_t *bit_fin_out) {
    Busqueda bq[ONDA_HILOS_MAX + 1];
    size_t k, ac, ultimo_hilo;
    uint64_t prev, fin_usado;
    if (bit_fin_out) *bit_fin_out = bit_fin;
    if (nc < 2 || bit_fin <= bit_ini + SEPARACION_MIN) return 0;
    if (nc > ONDA_HILOS_MAX) nc = ONDA_HILOS_MAX;
    memset(bq, 0, sizeof bq);
    fronteras[0] = bit_ini;
    fin_usado = bit_fin;
    ultimo_hilo = buscar_fin ? nc : (nc - 1u);
    if (ultimo_hilo >= ONDA_HILOS_MAX + 1u) return 0;
    for (k = 1; k <= ultimo_hilo; k++) {
        uint64_t span = bit_fin - bit_ini;
        uint64_t obj, min, upper;
        if (k == nc && buscar_fin) {
            obj = bit_fin;
            min = bit_fin;  // solo hacia delante; nunca antes de fronteras[nc-1]
            upper = bit_fin + MARGEN_BITS;
            if (upper < bit_fin) upper = (uint64_t)n * 8u;  // desbordamiento
            if (upper > (uint64_t)n * 8u) upper = (uint64_t)n * 8u;
        } else {
            uint64_t next_obj;
            obj = bit_ini + span * k / nc;
            if (obj >= bit_fin) continue;
            if (k + 1u < nc)
                next_obj = bit_ini + span * (k + 1u) / nc;
            else
                next_obj = bit_fin;
            min = obj;
            upper = obj + MARGEN_BITS;
            if (next_obj > SEPARACION_MIN && next_obj - SEPARACION_MIN < upper)
                upper = next_obj - SEPARACION_MIN;
            if (upper <= obj) continue;
        }
        bq[k].src = src;
        bq[k].n = n;
        bq[k].minimo = min;
        bq[k].objetivo = obj;
        bq[k].maximo = upper;
        if (!dec_pool[k]) dec_pool[k] = calloc(1, sizeof *dec_pool[k]);
        if (!val_pool[k]) val_pool[k] = malloc(32768u + 65536u);
        bq[k].dec_reuso = dec_pool[k];
        bq[k].val_reuso = val_pool[k];
    }
    onda_pool_ejecutar(pool, trabajo_busqueda, bq, sizeof bq[0], 1, (int)ultimo_hilo);
    if (buscar_fin) {
        if (bq[nc].ok && bq[nc].hallada >= bit_fin) {
            fin_usado = bq[nc].hallada;
        } else {
            if (!dec_pool[0]) dec_pool[0] = calloc(1, sizeof *dec_pool[0]);
            if (!val_pool[0]) val_pool[0] = malloc(32768u + 65536u);
            if (!dec_pool[0] || !val_pool[0]) return 0;
            uint64_t hallada = 0;
            uint64_t minimo = bit_fin;
            uint64_t maximo = bit_fin + MARGEN_BITS * 4u;
            if (maximo < bit_fin || maximo > (uint64_t)n * 8u) maximo = (uint64_t)n * 8u;
            decod_reiniciar(dec_pool[0]);
            memset(val_pool[0], 0, 32768u);
            if (!buscar_frontera(src, n, minimo, bit_fin, maximo, &hallada, dec_pool[0],
                                 val_pool[0]) ||
                hallada < bit_fin) {
                return 0;
            }
            fin_usado = hallada;
        }
    }
    if (bit_fin_out) *bit_fin_out = fin_usado;
    if (fin_usado <= bit_ini) return 0;
    prev = bit_ini;
    ac = 1;
    for (k = 1; k < nc; k++) {
        uint64_t h = bq[k].hallada;
        if (bq[k].ok && h >= prev + SEPARACION_MIN && h + SEPARACION_MIN <= fin_usado) {
            fronteras[ac++] = h;
            prev = h;
        }
    }
    if (ac >= 2 && fronteras[ac - 1u] >= fin_usado) return 0;
    return ac;
}

static int lanzar_trozos_onda(OndaPool *pool, TrozoOnda *ts, size_t nt) {
    for (size_t k = 0; k < nt; k++) ts[k].fallo = 0;
    onda_pool_ejecutar(pool, trabajo_trozo_onda, ts, sizeof ts[0], 0, (int)nt);
    return 0;
}

static int lanzar_resolver_onda(OndaPool *pool, ResolverOnda *rs, size_t nt) {
    for (size_t k = 0; k < nt; k++) rs[k].fallo = 0;
    onda_pool_ejecutar(pool, trabajo_resolver_onda, rs, sizeof rs[0], 0, (int)nt);
    return 0;
}

// Resuelve solo la cola de 32 KB de un tramo especulativo contra su ventana.
static void cola_desde_u16(const TrozoOnda *t, const uint8_t *win, uint8_t *win_sig) {
    uint8_t tmp[32768];
    if (t->largo == 0) {
        memcpy(win_sig, win, 32768u);
        return;
    }
    if (t->clean_len >= 32768u && t->bytes) {
        memcpy(win_sig, t->bytes + (t->clean_len - 32768u), 32768u);
        return;
    }
    if (t->clean_len > 0) {
        if (t->pre_len >= 32768u) {
            if (t->anillo16)
                resolver_u16_bloque(t->anillo16 + 32768 + (t->pre_len - 32768u), win_sig, 32768u,
                                    win);
            else
                memcpy(win_sig, win, 32768u);
            ventana_avanzar(win_sig, t->bytes, t->clean_len);
        } else {
            memcpy(win_sig, win, 32768u);
            if (t->pre_len > 0 && t->anillo16) {
                resolver_u16_bloque(t->anillo16 + 32768, tmp, t->pre_len, win);
                ventana_avanzar(win_sig, tmp, t->pre_len);
            }
            if (t->bytes) ventana_avanzar(win_sig, t->bytes, t->clean_len);
        }
        return;
    }
    memcpy(win_sig, win, 32768u);
    if (t->bytes) {
        ventana_avanzar(win_sig, t->bytes, t->largo);
        return;
    }
    if (!t->anillo16) return;
    if (t->largo >= 32768u) {
        resolver_u16_bloque(t->anillo16 + 32768 + (t->largo - 32768u), win_sig, 32768u, win);
    } else {
        resolver_u16_bloque(t->anillo16 + 32768, tmp, (size_t)t->largo, win);
        ventana_avanzar(win_sig, tmp, t->largo);
    }
}

typedef struct {
    TrozoOnda *t;
    uint8_t *dst;
    const uint8_t *win;
    int calcular_adler;
    uint32_t adler;
    int fallo;
} ResolverBuf;

static void *trabajo_resolver_buf(void *arg) {
    ResolverBuf *w = arg;
    TrozoOnda *t = w->t;
    w->fallo = 0;
    w->adler = 1;
    if (t->largo == 0) return NULL;
    if (t->pre_len > 0) {
        if (!t->anillo16) {
            w->fallo = 1;
            return NULL;
        }
        resolver_u16_bloque(t->anillo16 + 32768, w->dst, t->pre_len, w->win);
        if (t->clean_len > 0) {
            if (!t->bytes) {
                w->fallo = 1;
                return NULL;
            }
            memcpy(w->dst + t->pre_len, t->bytes, t->clean_len);
        }
    } else if (t->bytes) {
        memcpy(w->dst, t->bytes, (size_t)t->largo);
    } else if (t->anillo16) {
        resolver_u16_bloque(t->anillo16 + 32768, w->dst, (size_t)t->largo, w->win);
    } else {
        w->fallo = 1;
        return NULL;
    }
    if (w->calcular_adler) w->adler = adler32_bloque(1, w->dst, (size_t)t->largo);
    return NULL;
}

// Camino de un solo pase por oleadas para inflar_paralelo() sobre un búfer
// destino completo. Evita la doble decodificación (p1 + p2) del camino de
// tramos clásico. Devuelve bytes escritos o -1 para caer al respaldo.
// ponytail: tope de 128 MiB por tramo exacto (ONDA_EXACTO_TOPE) para acotar la
// memoria temporal; bloques aún mayores caen al camino de 2 pases / secuencial.
static ptrdiff_t inflar_paralelo_ondas(const uint8_t *p, size_t m, uint8_t *dst, size_t cap,
                                       int crudo, int hilos) {
    size_t nc_max = (size_t)hilos;
    uint64_t bit_pos = 0;
    uint64_t total = 0;
    uint32_t adler = 1;
    uint32_t adler_esperado = 0;
    uint8_t win[32768];
    uint8_t (*wins)[32768] = NULL;
    Decod *dec_pool[ONDA_HILOS_MAX + 1];
    uint8_t *val_pool[ONDA_HILOS_MAX + 1];
    uint8_t *anillo_pool[ONDA_HILOS_MAX];
    OndaPool pool;
    TrozoOnda ts[ONDA_HILOS_MAX];
    ResolverBuf rbs[ONDA_HILOS_MAX];
    uint64_t fronteras[ONDA_HILOS_MAX + 1];
    uint64_t offs[ONDA_HILOS_MAX];
    int ventana_ok = 0;
    int visto_final = 0;
    ptrdiff_t r = -1;
    size_t k;
    size_t onda_trozo;

    memset(&pool, 0, sizeof pool);
    memset(dec_pool, 0, sizeof dec_pool);
    memset(val_pool, 0, sizeof val_pool);
    memset(anillo_pool, 0, sizeof anillo_pool);
    memset(ts, 0, sizeof ts);
    memset(rbs, 0, sizeof rbs);

    if (nc_max > ONDA_HILOS_MAX) nc_max = ONDA_HILOS_MAX;
    if (nc_max < 2 || m < (((size_t)4) << 20) || cap == 0) return -1;

    onda_trozo = m / nc_max;
    if (onda_trozo < (((size_t)512) << 10)) onda_trozo = ((size_t)512) << 10;
    if (onda_trozo > (((size_t)2) << 20)) onda_trozo = ((size_t)2) << 20;

    wins = calloc(ONDA_HILOS_MAX, 32768u);
    if (!wins) return -1;
    memset(win, 0, sizeof win);
    onda_pool_inicia(&pool, (int)nc_max);

    while (!visto_final && bit_pos < (uint64_t)m * 8u) {
        size_t byte_ini = (size_t)(bit_pos >> 3);
        size_t resto = (byte_ini < m) ? (m - byte_ini) : 0;
        size_t nc = nc_max;
        uint64_t bit_fin_obj;
        uint64_t bit_fin;
        int ultima_onda;
        size_t nfront;

        if (resto == 0) break;
        if (resto < nc * (((size_t)256) << 10)) {
            nc = resto / (((size_t)256) << 10);
            if (nc < 2) nc = 2;
        }
        if (nc > nc_max) nc = nc_max;

        bit_fin_obj = bit_pos + (uint64_t)nc * (uint64_t)onda_trozo * 8u;
        if (bit_fin_obj < bit_pos || bit_fin_obj >= (uint64_t)m * 8u ||
            resto <= nc * onda_trozo + (onda_trozo >> 1)) {
            bit_fin_obj = (uint64_t)m * 8u;
            ultima_onda = 1;
        } else {
            ultima_onda = 0;
        }
        bit_fin = bit_fin_obj;

        nfront = fronteras_onda(&pool, dec_pool, val_pool, p, m, bit_pos,
                                ultima_onda ? bit_fin : bit_fin_obj, nc, fronteras,
                                ultima_onda ? 0 : 1, &bit_fin);
        if (!ultima_onda) {
            if (nfront == 0 || bit_fin <= bit_pos) {
                nfront = 1;
                fronteras[0] = bit_pos;
                bit_fin = bit_pos + (uint64_t)onda_trozo * 8u;
                if (bit_fin < bit_pos || bit_fin >= (uint64_t)m * 8u) {
                    bit_fin = (uint64_t)m * 8u;
                    ultima_onda = 1;
                }
            } else if (bit_fin >= (uint64_t)m * 8u) {
                ultima_onda = 1;
            }
        }
        if (nfront < 2) {
            if (ultima_onda && resto > onda_trozo * 2u) {
                ultima_onda = 0;
                bit_fin = bit_pos + (uint64_t)onda_trozo * 8u;
                if (bit_fin < bit_pos || bit_fin >= (uint64_t)m * 8u) {
                    bit_fin = (uint64_t)m * 8u;
                    ultima_onda = 1;
                }
            }
            nfront = 1;
            fronteras[0] = bit_pos;
        }
        nc = nfront;

        for (k = 0; k < nc; k++) {
            TrozoOnda *t = &ts[k];
            trozo_onda_liberar(t);
            memset(t, 0, sizeof *t);
            t->src = p;
            t->n = m;
            t->inicio_bits = (k == 0) ? bit_pos : fronteras[k];
            t->fin_bits = (k + 1u < nc) ? fronteras[k + 1u] : (ultima_onda ? 0 : bit_fin);
            t->ultimo = ultima_onda && (k + 1u == nc);
            t->crudo = crudo;
            t->cap = (uint64_t)cap > total ? (uint64_t)cap - total : 0;
            t->especulativo = (k != 0);
            t->tiene_ventana = ventana_ok;
            t->ventana = ventana_ok ? win : NULL;
            if (!dec_pool[k]) dec_pool[k] = calloc(1, sizeof *dec_pool[k]);
            if (!anillo_pool[k]) anillo_pool[k] = malloc(32768u + ANILLO_CAP);
            t->dec_reuso = dec_pool[k];
            t->anillo_reuso = anillo_pool[k];
        }

        if (nc == 1) {
            if (decodificar_exacto_bytes(&ts[0])) goto salir;
        } else if (lanzar_trozos_onda(&pool, ts, nc)) {
            if (ts[0].fallo) goto salir;
        }

        {
            uint64_t prev_fin = bit_pos;
            uint64_t base = total;
            memcpy(wins[0], win, 32768u);
            for (k = 0; k < nc; k++) {
                TrozoOnda *t = &ts[k];
                int skipped = 0;
                if (k > 0 && prev_fin >= t->fin_bits && !t->ultimo && t->fin_bits != 0) {
                    trozo_onda_liberar(t);
                    t->especulativo = 0;
                    t->inicio_bits = prev_fin;
                    t->fin_real = prev_fin;
                    t->largo = 0;
                    t->pre_len = 0;
                    t->clean_len = 0;
                    t->fallo = 0;
                    t->final_visto = 0;
                    skipped = 1;
                } else if (k > 0 && (t->fallo || t->inicio_bits != prev_fin || ts[k - 1u].fallo)) {
                    uint64_t nf = 0;
                    size_t j;
                    int ult = t->ultimo;
                    trozo_onda_liberar(t);
                    t->especulativo = 0;
                    t->inicio_bits = prev_fin;
                    t->cap = (uint64_t)cap > base ? (uint64_t)cap - base : 0;
                    t->tiene_ventana = ventana_ok || base >= 32768u;
                    t->ventana = t->tiene_ventana ? wins[k] : NULL;
                    t->fallo = 0;
                    t->tope = 0;
                    t->final_visto = 0;
                    t->pre_len = 0;
                    t->clean_len = 0;
                    for (j = k + 1u; j < nc; j++) {
                        if (ts[j].inicio_bits > prev_fin) {
                            nf = ts[j].inicio_bits;
                            break;
                        }
                    }
                    if (!nf) {
                        if (!ultima_onda)
                            nf = bit_fin;
                        else
                            ult = 1;
                    }
                    t->fin_bits = nf;
                    t->ultimo = ult;
                    if (decodificar_exacto_bytes(t)) goto salir;
                } else if (t->fallo) {
                    goto salir;
                }
                if (!skipped) {
                    if (!t->final_visto && t->fin_real <= t->inicio_bits) goto salir;
                    if (t->fin_real > (uint64_t)m * 8u) goto salir;
                }
                offs[k] = base;
                if (base > (uint64_t)cap || t->largo > (uint64_t)cap - base) goto salir;
                base += t->largo;
                if (t->ultimo || t->final_visto) {
                    adler_esperado = t->adler_esperado;
                    visto_final = 1;
                    cola_desde_u16(t, wins[k], win);
                    prev_fin = t->fin_real;
                    for (size_t j = k + 1u; j < nc; j++) trozo_onda_liberar(&ts[j]);
                    nc = k + 1u;
                    break;
                }
                if (k + 1u < nc) {
                    cola_desde_u16(t, wins[k], wins[k + 1u]);
                    if (base < 32768u) goto salir;
                } else {
                    cola_desde_u16(t, wins[k], win);
                }
                prev_fin = t->fin_real;
            }
            if (base >= 32768u) ventana_ok = 1;

            for (k = 0; k < nc; k++) {
                rbs[k].t = &ts[k];
                rbs[k].dst = dst + (size_t)offs[k];
                rbs[k].win = wins[k];
                rbs[k].calcular_adler = !crudo;
                rbs[k].adler = 1;
                rbs[k].fallo = 0;
            }
            if (nc == 1)
                trabajo_resolver_buf(&rbs[0]);
            else
                onda_pool_ejecutar(&pool, trabajo_resolver_buf, rbs, sizeof rbs[0], 0, (int)nc);

            for (k = 0; k < nc; k++) {
                if (rbs[k].fallo) goto salir;
                if (!crudo) adler = adler32_combinar(adler, rbs[k].adler, ts[k].largo);
                trozo_onda_liberar(&ts[k]);
            }
            total = base;
            bit_pos = prev_fin;
        }

        if (ultima_onda || visto_final) break;
        if ((size_t)(bit_pos >> 3) <= byte_ini) goto salir;
    }

    if (!visto_final) goto salir;
    if (!crudo && adler != adler_esperado) goto salir;
    if (total > (uint64_t)PTRDIFF_MAX) goto salir;
    r = (ptrdiff_t)total;

salir:
    onda_pool_destruir(&pool);
    for (k = 0; k < ONDA_HILOS_MAX; k++) {
        trozo_onda_liberar(&ts[k]);
        free(anillo_pool[k]);
    }
    for (k = 0; k < ONDA_HILOS_MAX + 1u; k++) {
        if (dec_pool[k]) {
            free(dec_pool[k]->marcas);
            free(dec_pool[k]);
        }
        free(val_pool[k]);
    }
    free(wins);
    return r;
}

// Camino de un solo pase por oleadas. 0 si escribió out_rgb y el Adler cuadra.
static int inflar_rgb8_ondas(const uint8_t *src, size_t n, const uint8_t *p, size_t m, int crudo,
                             int hilos, int64_t src_w, int64_t src_h, int dst_w, int dst_h,
                             uint64_t total_esperado, uint64_t fila_bytes, const uint16_t *dx_lut,
                             const uint16_t *dy_lut, const int64_t *dx_end, const uint32_t *cnt_x,
                             const uint32_t *cnt_y, uint8_t *out_rgb, const char **razon_out) {
    size_t nc_max = (size_t)hilos;
    size_t soltado = 0;
    uint64_t bit_pos = 0;
    uint64_t total = 0;
    uint32_t adler = 1;
    uint32_t adler_esperado = 0;
    uint8_t win[32768];
    uint8_t (*wins)[32768] = NULL;
    Decod *dec_pool[ONDA_HILOS_MAX + 1];
    uint8_t *val_pool[ONDA_HILOS_MAX + 1];
    uint8_t *anillo_pool[ONDA_HILOS_MAX];
    uint32_t *acc_pool[ONDA_HILOS_MAX];
    size_t acc_cap[ONDA_HILOS_MAX];
    OndaPool pool;
    TrozoOnda ts[ONDA_HILOS_MAX];
    ResolverOnda rs[ONDA_HILOS_MAX];
    ReductorTramo rts[ONDA_HILOS_MAX];
    uint64_t fronteras[ONDA_HILOS_MAX + 1];
    uint64_t offs[ONDA_HILOS_MAX];
    uint32_t *acc_global = NULL;
    int ventana_ok = 0;
    int visto_final = 0;
    int r = -1;
    size_t k;
    size_t onda_trozo;
    uint64_t est;
    const char *razon = "front";

    memset(&pool, 0, sizeof pool);
    memset(dec_pool, 0, sizeof dec_pool);
    memset(val_pool, 0, sizeof val_pool);
    memset(anillo_pool, 0, sizeof anillo_pool);
    memset(acc_pool, 0, sizeof acc_pool);
    memset(acc_cap, 0, sizeof acc_cap);

    if (nc_max > ONDA_HILOS_MAX) nc_max = ONDA_HILOS_MAX;
    if (nc_max < 2 || m < ONDA_MIN_STREAM) {
        if (razon_out) *razon_out = "front";
        return -1;
    }

    est = total_esperado ? ((uint64_t)m * (8ull << 20)) / total_esperado : (uint64_t)ONDA_TROZO;
    if (est < (256ull << 10)) est = 256ull << 10;
    if (est > (4ull << 20)) est = 4ull << 20;
    onda_trozo = (size_t)est;

    wins = calloc(ONDA_HILOS_MAX, 32768u);
    acc_global = calloc((size_t)dst_h * (size_t)dst_w * 3u, sizeof *acc_global);
    if (!wins || !acc_global) {
        free(wins);
        free(acc_global);
        if (razon_out) *razon_out = "alloc";
        return -1;
    }
    memset(win, 0, sizeof win);
    memset(ts, 0, sizeof ts);
    memset(rts, 0, sizeof rts);
    onda_pool_inicia(&pool, (int)nc_max);

    while (!visto_final && bit_pos < (uint64_t)m * 8u) {
        size_t byte_ini = (size_t)(bit_pos >> 3);
        size_t resto = (byte_ini < m) ? (m - byte_ini) : 0;
        size_t nc = nc_max;
        uint64_t bit_fin_obj;
        uint64_t bit_fin;
        int ultima_onda;
        size_t nfront;

        if (resto == 0) break;
        if (resto < onda_trozo * 2u) nc = 2;
        if (nc > nc_max) nc = nc_max;
        if (resto / onda_trozo + 1u < nc) nc = resto / onda_trozo + 1u;
        if (nc < 2) nc = 2;

        bit_fin_obj = bit_pos + (uint64_t)nc * (uint64_t)onda_trozo * 8u;
        if (bit_fin_obj > (uint64_t)m * 8u) bit_fin_obj = (uint64_t)m * 8u;
        ultima_onda = bit_fin_obj >= (uint64_t)m * 8u;
        bit_fin = bit_fin_obj;

        nfront = fronteras_onda(&pool, dec_pool, val_pool, p, m, bit_pos,
                                ultima_onda ? bit_fin : bit_fin_obj, nc, fronteras,
                                ultima_onda ? 0 : 1, &bit_fin);
        if (!ultima_onda) {
            if (nfront == 0 || bit_fin <= bit_pos) {
                // Bloque gigante/fijo/almacenado sin frontera cercana a bit_fin_obj:
                // avanzar una oleada en serie hasta la siguiente frontera real y
                // retomar oleadas paralelas en la siguiente iteración.
                nfront = 1;
                fronteras[0] = bit_pos;
                bit_fin = bit_pos + (uint64_t)onda_trozo * 8u;
                if (bit_fin < bit_pos || bit_fin >= (uint64_t)m * 8u) {
                    bit_fin = (uint64_t)m * 8u;
                    ultima_onda = 1;
                }
            } else if (bit_fin >= (uint64_t)m * 8u) {
                ultima_onda = 1;
            }
        }
        if (nfront < 2) {
            // Sin cortes interiores: un solo tramo exacto para esta oleada.
            if (ultima_onda && resto > onda_trozo * 2u) {
                ultima_onda = 0;
                bit_fin = bit_pos + (uint64_t)onda_trozo * 8u;
                if (bit_fin < bit_pos || bit_fin >= (uint64_t)m * 8u) {
                    bit_fin = (uint64_t)m * 8u;
                    ultima_onda = 1;
                }
            }
            nfront = 1;
            fronteras[0] = bit_pos;
        }
        nc = nfront;

        for (k = 0; k < nc; k++) {
            TrozoOnda *t = &ts[k];
            trozo_onda_liberar(t);
            memset(t, 0, sizeof *t);
            t->src = p;
            t->n = m;
            t->inicio_bits = (k == 0) ? bit_pos : fronteras[k];
            t->fin_bits = (k + 1u < nc) ? fronteras[k + 1u] : (ultima_onda ? 0 : bit_fin);
            t->ultimo = ultima_onda && (k + 1u == nc);
            t->crudo = crudo;
            t->cap = total_esperado > total ? total_esperado - total : 0;
            t->especulativo = (k != 0);
            t->tiene_ventana = ventana_ok;
            t->ventana = ventana_ok ? win : NULL;
            if (!dec_pool[k]) dec_pool[k] = calloc(1, sizeof *dec_pool[k]);
            if (!anillo_pool[k]) anillo_pool[k] = malloc(32768u + ANILLO_CAP);
            t->dec_reuso = dec_pool[k];
            t->anillo_reuso = anillo_pool[k];
        }

        if (nc == 1) {
            if (decodificar_exacto_bytes(&ts[0])) {
                razon = "t0";
                goto salir;
            }
        } else if (lanzar_trozos_onda(&pool, ts, nc)) {
            // El tramo 0 es exacto: si falló, no hay costura que salvar.
            if (ts[0].fallo) {
                razon = "t0";
                goto salir;
            }
        }

        // Costura en serie: fronteras, redecodificación puntual y ventanas.
        {
            uint64_t prev_fin = bit_pos;
            uint64_t base = total;
            memcpy(wins[0], win, 32768u);
            for (k = 0; k < nc; k++) {
                TrozoOnda *t = &ts[k];
                int skipped = 0;
                if (k > 0 && prev_fin >= t->fin_bits && !t->ultimo && t->fin_bits != 0) {
                    trozo_onda_liberar(t);
                    t->especulativo = 0;
                    t->inicio_bits = prev_fin;
                    t->fin_real = prev_fin;
                    t->largo = 0;
                    t->pre_len = 0;
                    t->clean_len = 0;
                    t->fallo = 0;
                    t->final_visto = 0;
                    skipped = 1;
                } else if (k > 0 && (t->fallo || t->inicio_bits != prev_fin || ts[k - 1u].fallo)) {
                    uint64_t nf = 0;
                    size_t j;
                    int ult = t->ultimo;
                    trozo_onda_liberar(t);
                    t->especulativo = 0;
                    t->inicio_bits = prev_fin;
                    t->tiene_ventana = ventana_ok || base >= 32768u;
                    t->ventana = t->tiene_ventana ? wins[k] : NULL;
                    t->fallo = 0;
                    t->tope = 0;
                    t->final_visto = 0;
                    t->pre_len = 0;
                    t->clean_len = 0;
                    for (j = k + 1u; j < nc; j++) {
                        if (ts[j].inicio_bits > prev_fin) {
                            nf = ts[j].inicio_bits;
                            break;
                        }
                    }
                    if (!nf) {
                        if (!ultima_onda)
                            nf = bit_fin;
                        else
                            ult = 1;
                    }
                    t->fin_bits = nf;
                    t->ultimo = ult;
                    if (decodificar_exacto_bytes(t)) {
                        razon = "stitch_redec";
                        goto salir;
                    }
                } else if (t->fallo) {
                    razon = (k == 0) ? "t0" : "stitch_redec";
                    goto salir;
                }
                if (!skipped) {
                    if (!t->final_visto && t->fin_real <= t->inicio_bits) {
                        razon = "stitch_fin";
                        goto salir;
                    }
                    if (t->fin_real > (uint64_t)m * 8u) {
                        razon = "stitch_fin";
                        goto salir;
                    }
                }
                offs[k] = base;
                if (base > total_esperado || t->largo > total_esperado - base) {
                    razon = "stitch_ovf";
                    goto salir;
                }
                base += t->largo;
                if (t->ultimo || t->final_visto) {
                    adler_esperado = t->adler_esperado;
                    visto_final = 1;
                    cola_desde_u16(t, wins[k], win);
                    prev_fin = t->fin_real;
                    {
                        size_t j;
                        for (j = k + 1u; j < nc; j++) trozo_onda_liberar(&ts[j]);
                    }
                    nc = k + 1u;
                    break;
                }
                if (k + 1u < nc) {
                    cola_desde_u16(t, wins[k], wins[k + 1u]);
                    if (base < 32768u) {
                        razon = "stitch_ovf";
                        goto salir;
                    }
                } else {
                    cola_desde_u16(t, wins[k], win);
                }
                prev_fin = t->fin_real;
            }
            if (base >= 32768u) ventana_ok = 1;

            // Resolver + cajas + Adler en paralelo, cada tramo con su ventana.
            for (k = 0; k < nc; k++) {
                TrozoOnda *t = &ts[k];
                uint64_t p0 = offs[k];
                uint64_t p1 = t->largo ? offs[k] + t->largo - 1u : offs[k];
                int64_t sy0 = (int64_t)(p0 / fila_bytes);
                int64_t sy1 = (int64_t)(p1 / fila_bytes);
                ReductorTramo *rt = &rts[k];
                if (sy0 >= src_h) sy0 = src_h - 1;
                if (sy1 >= src_h) sy1 = src_h - 1;
                if (sy0 < 0) sy0 = 0;
                if (sy1 < 0) sy1 = 0;
                memset(rt, 0, sizeof *rt);
                rt->src_w = src_w;
                rt->src_h = src_h;
                rt->dst_w = dst_w;
                rt->dst_h = dst_h;
                rt->dy0 = dy_lut[sy0];
                rt->dy1 = dy_lut[sy1];
                rt->dx_lut = dx_lut;
                rt->dx_end = dx_end;
                rt->dy_lut = dy_lut;
                rt->adler = 1;
                {
                    size_t need_acc = (size_t)(rt->dy1 - rt->dy0 + 1) * (size_t)dst_w * 3u;
                    if (need_acc > acc_cap[k]) {
                        uint32_t *na = realloc(acc_pool[k], need_acc * sizeof *na);
                        if (!na) {
                            razon = "alloc";
                            goto salir;
                        }
                        acc_pool[k] = na;
                        acc_cap[k] = need_acc;
                    }
                    memset(acc_pool[k], 0, need_acc * sizeof *acc_pool[k]);
                    rt->acc = acc_pool[k];
                }
                rs[k].t = t;
                rs[k].rt = rt;
                rs[k].win = wins[k];
                rs[k].abs_pos = offs[k];
                rs[k].fallo = 0;
            }
            if (nc == 1) trabajo_resolver_onda(&rs[0]);
            else if (lanzar_resolver_onda(&pool, rs, nc)) {
                razon = "resolve";
                goto salir;
            }
            for (k = 0; k < nc; k++) {
                ReductorTramo *rt = &rts[k];
                int dy;
                if (rs[k].fallo || rt->error) {
                    razon = "resolve";
                    goto salir;
                }
                adler = adler32_combinar(adler, rt->adler, ts[k].largo);
                for (dy = rt->dy0; dy <= rt->dy1; dy++) {
                    uint32_t *dst_f = acc_global + (size_t)dy * (size_t)dst_w * 3u;
                    const uint32_t *src_f =
                        rt->acc + (size_t)(dy - rt->dy0) * (size_t)dst_w * 3u;
                    size_t i;
                    for (i = 0; i < (size_t)dst_w * 3u; i++) dst_f[i] += src_f[i];
                }
                trozo_onda_liberar(&ts[k]);
                rt->acc = NULL;
            }
            total = base;
            bit_pos = prev_fin;
        }

        if (!crudo && n >= (64u << 20)) {
            size_t cur = (size_t)(p - src) + (size_t)(bit_pos >> 3);
            if (cur > soltado) {
                soltar_src_apple(src, n, soltado, cur);
                soltado = cur;
            }
        }
        if (ultima_onda || visto_final) break;
        if ((size_t)(bit_pos >> 3) <= byte_ini) {
            razon = "stitch_fin";
            goto salir;
        }
    }

    if (total != total_esperado) {
        razon = "total";
        goto salir;
    }
    if (!crudo && adler != adler_esperado) {
        razon = "adler";
        goto salir;
    }

    for (int dy = 0; dy < dst_h; dy++) {
        uint64_t cy = cnt_y[dy];
        const uint32_t *src_f = acc_global + (size_t)dy * (size_t)dst_w * 3u;
        uint8_t *dst_f = out_rgb + (size_t)dy * (size_t)dst_w * 3u;
        int dx;
        for (dx = 0; dx < dst_w; dx++) {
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
    r = 0;

salir:
    if (razon_out) *razon_out = (r == 0) ? "ondas" : razon;
    onda_pool_destruir(&pool);
    for (k = 0; k < ONDA_HILOS_MAX; k++) {
        trozo_onda_liberar(&ts[k]);
        free(anillo_pool[k]);
        free(acc_pool[k]);
    }
    for (k = 0; k < ONDA_HILOS_MAX + 1u; k++) {
        if (dec_pool[k]) {
            free(dec_pool[k]->marcas);
            free(dec_pool[k]);
        }
        free(val_pool[k]);
    }
    free(wins);
    free(acc_global);
    return r;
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
    int64_t *dx_end = malloc((size_t)dst_w * sizeof *dx_end);
    int res = -1;
    size_t k;
    int traza = getenv("ANACLETO_TRAZA") != NULL;
    int respaldo = 0;
    const char *fb_razon = "ok";
    char fb_ondas[64] = {0};
    const char *ondas_razon = "front";
    size_t redec = 0;
    double t0 = 0.0, t_front = 0.0, t_p1 = 0.0, t_p2 = 0.0;

    if (!fronteras || !tramos || !reductores || !ids || !rascunho ||
        !dx_lut || !dy_lut || !cnt_x || !cnt_y || !dx_end) {
        fb_razon = "alloc";
        goto fin;
    }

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
    {
        int64_t acum = 0;
        for (int dx = 0; dx < dst_w; dx++) {
            acum += cnt_x[dx];
            dx_end[dx] = acum;
        }
    }

    if (hilos <= 1 || m < (((size_t)4) << 20)) {
        fb_razon = "small";
        goto secuencial;
    }
    if (m >= ONDA_MIN_STREAM) {
        if (traza) t0 = ahora_seg();
        if (inflar_rgb8_ondas(src, n, p, m, crudo, hilos, src_w, src_h, dst_w, dst_h,
                              total_esperado, fila_bytes, dx_lut, dy_lut, dx_end, cnt_x, cnt_y,
                              out_rgb, &ondas_razon) == 0) {
            if (traza) t_p1 = ahora_seg() - t0;
            res = 0;
            fb_razon = "ondas";
            goto fin;
        }
        snprintf(fb_ondas, sizeof fb_ondas, "ondas_fb:%s", ondas_razon ? ondas_razon : "front");
        fb_razon = fb_ondas;
    }
    (void)fb_ondas;
    (void)ondas_razon;
    if (traza) t0 = ahora_seg();
    {
        size_t ntp = fronteras_en_paralelo(p, m, nt, hilos_ef, fronteras);
        if (ntp >= 2) {
            nt = ntp;
        } else {
            uint8_t *anillo_val = malloc(32768u + 65536u);
            if (!anillo_val) {
                k = 1;
            } else {
                memset(anillo_val, 0, 32768u);
                for (k = 1; k < nt; k++) {
                    uint64_t objetivo_bits = ((uint64_t)m * 8) * k / nt;
                    uint64_t minimo = fronteras[k - 1] + SEPARACION_MIN;
                    uint64_t hallada = 0;
                    if (minimo >= (uint64_t)m * 8) break;
                    if (objetivo_bits < minimo) objetivo_bits = minimo;
                    if (!buscar_frontera(p, m, minimo, objetivo_bits, 0, &hallada, rascunho, anillo_val))
                        break;
                    fronteras[k] = hallada;
                }
                free(anillo_val);
            }
            nt = k;
        }
    }
    if (traza) {
        t_front = ahora_seg() - t0;
        t0 = ahora_seg();
    }
    if (nt < 2) {
        fb_razon = "front";
        goto secuencial;
    }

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
    if (lanzar_y_esperar(tramos, ids, nt)) {
        fb_razon = "p1_launch";
        goto secuencial;
    }
    uint64_t base = 0;
    for (k = 0; k < nt; k++) {
        if (tramos[k].fallo) {
            fb_razon = "p1_fallo";
            goto secuencial;
        }
        if (k + 1 < nt && tramos[k].largo < 32768) {
            fb_razon = "p1_corto";
            goto secuencial;
        }
        tramos[k].base = base;
        tramos[k].largo1 = tramos[k].largo;
        if (base > total_esperado || tramos[k].largo > total_esperado - base) {
            fb_razon = "p1_tam";
            goto secuencial;
        }
        base += tramos[k].largo;
    }
    if (base != total_esperado) {
        fb_razon = "p1_tam";
        goto secuencial;
    }

    // Resolución simbólica en serie de las colas interiores: cada una se
    // resuelve contra la ya exacta del tramo anterior (la 0 es exacta y la
    // del último no la lee nadie).
    for (k = 1; k + 1 < nt; k++) {
        const uint8_t *prev = tramos[k - 1].cola;
        const uint16_t *c16 = tramos[k].cola16;
        uint8_t *dst_cola = tramos[k].cola;
        size_t i;
        if (!c16) {
            fb_razon = "p1_cola";
            goto secuencial;
        }
        for (i = 0; i < 32768u; i++) {
            uint16_t v = c16[i];
            dst_cola[i] = (v & 0x8000u) ? prev[v & 0x7FFFu] : (uint8_t)v;
        }
        free(tramos[k].cola16);
        tramos[k].cola16 = NULL;
    }
    if (traza) {
        t_p1 = ahora_seg() - t0;
        t0 = ahora_seg();
    }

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
        rt->dx_end = dx_end;
        rt->dy_lut = dy_lut;
        rt->adler = 1;
        int nrows = rt->dy1 - rt->dy0 + 1;
        rt->acc = calloc((size_t)nrows * (size_t)dst_w * 3u, sizeof *rt->acc);
        if (!rt->acc) {
            fb_razon = "alloc";
            goto fin;
        }
        t->fase = 3;
        t->fallo = 0;
        // ventana exacta y de solo lectura: nadie escribe colas en el pase 2
        t->ventana = k ? tramos[k - 1].cola : NULL;
        t->consumir = rgb8_consumir;
        t->consumir_ctx = rt;
    }
    if (lanzar_y_esperar(tramos, ids, nt)) {
        fb_razon = "p2_launch";
        goto secuencial;
    }
    for (k = 0; k < nt; k++) {
        if (tramos[k].fallo || tramos[k].largo != tramos[k].largo1 || reductores[k].error) {
            fb_razon = "p2_tramo";
            goto secuencial;
        }
    }
    {
        uint32_t adler = 1;
        for (k = 0; k < nt; k++)
            adler = adler32_combinar(adler, reductores[k].adler, tramos[k].largo);
        // Verifica la suma de Adler32 completa: si algún tramo leyó una ventana
        // especulativa distinta de la real, la suma falla y caemos al camino exacto.
        if (!crudo && adler != tramos[nt - 1].adler_esperado) {
            fb_razon = "adler";
            goto secuencial;
        }
    }
    if (traza) t_p2 = ahora_seg() - t0;

    // Combina los acumuladores por fila destino y divide por la cuenta exacta.
    uint64_t *fila_sum = malloc((size_t)dst_w * 3u * sizeof *fila_sum);
    if (!fila_sum) {
        fb_razon = "alloc";
        goto fin;
    }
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
    if (res != 0) respaldo = 1;
    // Respaldo de un solo hilo con búfer en anillo de 64 KB: garantiza nunca
    // reservar la imagen descomprimida completa aunque falle el corte paralelo.
    if (res != 0 && total_esperado > 0 && dst_w > 0 && dst_h > 0 &&
        dx_lut && dy_lut && cnt_x && cnt_y && dx_end) {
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
        rt_seq.dx_end = dx_end;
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
            }
            free(rt_seq.acc);
        }
    }

fin:
    if (traza)
        fprintf(stderr, "inflar_rgb8: nt=%zu front=%.3fs p1=%.3fs p2=%.3fs redec=%zu fb=%d(%s)\n",
                nt, t_front, t_p1, t_p2, redec, respaldo, fb_razon);
    if (tramos) {
        size_t j;
        for (j = 0; j < nt; j++) free(tramos[j].cola16);
    }
    if (reductores) {
        for (k = 0; k < nt; k++) free(reductores[k].acc);
    }
    free(dx_end);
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

// ------------------------------------------------ predictor PNG/TIFF en streaming (RGB8)

// Tope de fila cruda para inflar_paralelo_rgb8_pred_reducir (64 MiB), evita
// reservar filas descomunales con un src_w hostil.
#define PRED_MAX_FILA ((uint64_t)64u << 20)
// Máximo prefijo simbólico pre-resuelto en paralelo por tramo antes de caer al
// resuelto en bloque pequeño durante el consumo en serie.
#define PRED_PRE_PAR_MAX ((size_t)8u << 20)

static inline uint8_t paeth_pred_rgb8(int a, int b, int c) {
    // p - a = b - c (sin depender de a, acorta la cadena crítica horizontal).
    int pb_s = b - c;
    int pa_s = a - c;
    int pa = pb_s < 0 ? -pb_s : pb_s;
    int pb = pa_s < 0 ? -pa_s : pa_s;
    int pc_s = pa_s + pb_s;
    int pc = pc_s < 0 ? -pc_s : pc_s;
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    if (pb <= pc) return (uint8_t)b;
    return (uint8_t)c;
}

// Desfiltra una fila RGB8 (n = src_w * 3 bytes) de src hacia dst usando prev.
// Admite aliasing dst == src; prev no debe solaparse con dst.
static int png_desfiltrar_fila_rgb8(uint8_t *dst, const uint8_t *src, const uint8_t *prev,
                                    int64_t n, int filtro) {
    switch (filtro) {
    case 0:
        if (dst != src) memcpy(dst, src, (size_t)n);
        return 0;
    case 1: {  // Sub (y TIFF predictor 2 con bpp=3)
        uint8_t ar = 0, ag = 0, ab = 0;
        for (int64_t i = 0; i < n; i += 3) {
            ar = (uint8_t)(src[i] + ar);
            ag = (uint8_t)(src[i + 1] + ag);
            ab = (uint8_t)(src[i + 2] + ab);
            dst[i] = ar;
            dst[i + 1] = ag;
            dst[i + 2] = ab;
        }
        return 0;
    }
    case 2: {  // Up
        int64_t i = 0;
#if defined(ANACLETO_NEON) && defined(__aarch64__)
        for (; i + 16 <= n; i += 16)
            vst1q_u8(dst + i, vaddq_u8(vld1q_u8(src + i), vld1q_u8(prev + i)));
#endif
        for (; i < n; i++) dst[i] = (uint8_t)(src[i] + prev[i]);
        return 0;
    }
    case 3: {  // Average
        unsigned ar = 0, ag = 0, ab = 0;
        for (int64_t i = 0; i < n; i += 3) {
            ar = (unsigned)(uint8_t)(src[i] + ((ar + prev[i]) >> 1));
            ag = (unsigned)(uint8_t)(src[i + 1] + ((ag + prev[i + 1]) >> 1));
            ab = (unsigned)(uint8_t)(src[i + 2] + ((ab + prev[i + 2]) >> 1));
            dst[i] = (uint8_t)ar;
            dst[i + 1] = (uint8_t)ag;
            dst[i + 2] = (uint8_t)ab;
        }
        return 0;
    }
    case 4: {  // Paeth
        int ar = 0, ag = 0, ab = 0;
        int cr = 0, cg = 0, cb = 0;
        for (int64_t i = 0; i < n; i += 3) {
            int br = prev[i], bg = prev[i + 1], bb = prev[i + 2];
            ar = (int)(uint8_t)(src[i] + paeth_pred_rgb8(ar, br, cr));
            ag = (int)(uint8_t)(src[i + 1] + paeth_pred_rgb8(ag, bg, cg));
            ab = (int)(uint8_t)(src[i + 2] + paeth_pred_rgb8(ab, bb, cb));
            dst[i] = (uint8_t)ar;
            dst[i + 1] = (uint8_t)ag;
            dst[i + 2] = (uint8_t)ab;
            cr = br;
            cg = bg;
            cb = bb;
        }
        return 0;
    }
    default:
        return -1;
    }
}

// Acumula una fila completa RGB8 en la fila destino correspondiente.
static void rgb8_acumular_fila(uint32_t *fila_acc, const uint8_t *fila, int64_t src_w,
                               const uint16_t *dx_lut, const int64_t *dx_end) {
    int64_t sx = 0;
    size_t i = 0;
    while (sx < src_w) {
        int dx = dx_lut[sx];
        int64_t fin_sx = dx_end[dx];
        size_t run = (fin_sx > sx) ? (size_t)(fin_sx - sx) : 1u;
        size_t rem = (size_t)(src_w - sx);
        uint32_t ar = 0, ag = 0, ab = 0;
        size_t k = 0;
        if (run > rem) run = rem;
#if defined(ANACLETO_NEON) && defined(__aarch64__)
        while (k + 16 <= run) {
            size_t lim = k + 16384u;
            if (lim > run) lim = run;
            uint32x4_t vr = vdupq_n_u32(0);
            uint32x4_t vg = vdupq_n_u32(0);
            uint32x4_t vb = vdupq_n_u32(0);
            for (; k + 16 <= lim; k += 16, i += 48) {
                uint8x16x3_t px = vld3q_u8(fila + i);
                vr = vpadalq_u16(vr, vpaddlq_u8(px.val[0]));
                vg = vpadalq_u16(vg, vpaddlq_u8(px.val[1]));
                vb = vpadalq_u16(vb, vpaddlq_u8(px.val[2]));
            }
            ar += vaddvq_u32(vr);
            ag += vaddvq_u32(vg);
            ab += vaddvq_u32(vb);
        }
#endif
        for (; k + 4 <= run; k += 4, i += 12) {
            ar += (uint32_t)fila[i] + fila[i + 3] + fila[i + 6] + fila[i + 9];
            ag += (uint32_t)fila[i + 1] + fila[i + 4] + fila[i + 7] + fila[i + 10];
            ab += (uint32_t)fila[i + 2] + fila[i + 5] + fila[i + 8] + fila[i + 11];
        }
        for (; k < run; k++, i += 3) {
            ar += fila[i];
            ag += fila[i + 1];
            ab += fila[i + 2];
        }
        {
            uint32_t *p = fila_acc + (size_t)dx * 3u;
            p[0] += ar;
            p[1] += ag;
            p[2] += ab;
        }
        sx += (int64_t)run;
    }
}

typedef struct {
    int64_t src_w, src_h;
    int dst_w, dst_h;
    int es_png;  // 1: predictor 10..15 (byte de filtro por fila); 0: TIFF predictor 2
    int filtro;
    int64_t raw_fila_bytes;
    int64_t row_pos;  // 0 = esperando byte de filtro (si es_png) o inicio de fila (TIFF)
    int64_t sy;
    uint8_t *fila_act;
    uint8_t *fila_prev;
    uint32_t *acc_global;
    int dy0;  // fila destino inicial cubierta por acc_global (0 en el camino global)
    const uint16_t *dx_lut;
    const int64_t *dx_end;
    const uint16_t *dy_lut;
    uint32_t adler;
    int calcular_adler;
    int error;
} PredEstado;

static void pred_emitir_fila(PredEstado *ps, const uint8_t *src) {
    uint32_t *fila_acc =
        ps->acc_global + (size_t)(ps->dy_lut[ps->sy] - ps->dy0) * (size_t)ps->dst_w * 3u;
    int f = ps->es_png ? ps->filtro : 1;
    if (f == 0) {
        rgb8_acumular_fila(fila_acc, src, ps->src_w, ps->dx_lut, ps->dx_end);
        memcpy(ps->fila_prev, src, (size_t)ps->raw_fila_bytes);
        ps->sy++;
        ps->row_pos = 0;
        return;
    }
    if (png_desfiltrar_fila_rgb8(ps->fila_act, src, ps->fila_prev, ps->raw_fila_bytes, f) != 0) {
        ps->error = 1;
        return;
    }
    rgb8_acumular_fila(fila_acc, ps->fila_act, ps->src_w, ps->dx_lut, ps->dx_end);
    if (ps->es_png) {
        uint8_t *tmp = ps->fila_prev;
        ps->fila_prev = ps->fila_act;
        ps->fila_act = tmp;
    }
    ps->sy++;
    ps->row_pos = 0;
}

static void pred_consumir_bytes(PredEstado *ps, const uint8_t *buf, size_t n) {
    size_t pos = 0;
    if (ps->error || n == 0) return;
    if (ps->calcular_adler) ps->adler = adler32_bloque(ps->adler, buf, n);
    while (pos < n && !ps->error) {
        if (ps->sy >= ps->src_h) {
            ps->error = 1;
            return;
        }
        if (ps->es_png && ps->row_pos == 0) {
            int f = buf[pos++];
            if (f > 4) {
                ps->error = 1;
                return;
            }
            ps->filtro = f;
            // Si la fila entera viene contigua, desfiltra directo sin copiar antes.
            if (n - pos >= (size_t)ps->raw_fila_bytes) {
                pred_emitir_fila(ps, buf + pos);
                pos += (size_t)ps->raw_fila_bytes;
                continue;
            }
            ps->row_pos = 1;
            if (pos >= n) break;
        }
        if (!ps->es_png && ps->row_pos == 0 && n - pos >= (size_t)ps->raw_fila_bytes) {
            pred_emitir_fila(ps, buf + pos);
            pos += (size_t)ps->raw_fila_bytes;
            continue;
        }
        {
            int64_t llenado = ps->es_png ? (ps->row_pos - 1) : ps->row_pos;
            size_t falta = (size_t)(ps->raw_fila_bytes - llenado);
            size_t toma = n - pos;
            if (toma > falta) toma = falta;
            memcpy(ps->fila_act + llenado, buf + pos, toma);
            pos += toma;
            llenado += (int64_t)toma;
            ps->row_pos = ps->es_png ? (llenado + 1) : llenado;
            if (llenado == ps->raw_fila_bytes) pred_emitir_fila(ps, ps->fila_act);
        }
    }
}

static void pred_consumir_cb(void *ctx, const uint8_t *buf, size_t n, uint64_t abs_pos) {
    (void)abs_pos;
    pred_consumir_bytes(ctx, buf, n);
}

typedef struct {
    TrozoOnda *t;
    const uint8_t *win;
    uint8_t *pre_bytes;
    int calcular_adler;
    int adler_listo;
    uint32_t adler;
    int fallo;
} ResolverPredOnda;

static void *trabajo_resolver_pred_onda(void *arg) {
    ResolverPredOnda *w = arg;
    TrozoOnda *t = w->t;
    uint32_t ad_pre = 1, ad_clean = 1;
    w->fallo = 0;
    w->adler_listo = 0;
    w->adler = 1;
    w->pre_bytes = NULL;
    if (t->largo == 0) {
        w->adler_listo = 1;
        return NULL;
    }
    if (t->pre_len > 0) {
        if (!t->anillo16) {
            w->fallo = 1;
            return NULL;
        }
        if (t->pre_len <= PRED_PRE_PAR_MAX) {
            uint8_t *pb = malloc(t->pre_len);
            if (!pb) {
                w->fallo = 1;
                return NULL;
            }
            resolver_u16_bloque(t->anillo16 + 32768, pb, t->pre_len, w->win);
            if (w->calcular_adler) ad_pre = adler32_bloque(1, pb, t->pre_len);
            w->pre_bytes = pb;
        } else {
            // Prefijo grande: se resolverá por bloques en serie al consumir.
            if (w->calcular_adler) return NULL;
        }
    }
    if (t->clean_len > 0) {
        if (!t->bytes) {
            free(w->pre_bytes);
            w->pre_bytes = NULL;
            w->fallo = 1;
            return NULL;
        }
        if (w->calcular_adler) ad_clean = adler32_bloque(1, t->bytes, t->clean_len);
    }
    if (w->calcular_adler) {
        w->adler = t->pre_len > 0 ? adler32_combinar(ad_pre, ad_clean, t->clean_len) : ad_clean;
        w->adler_listo = 1;
    }
    return NULL;
}

static void pred_volcar_salida(int dst_w, int dst_h, const uint32_t *acc_global,
                               const uint32_t *cnt_x, const uint32_t *cnt_y,
                               uint8_t *out_rgb) {
    for (int dy = 0; dy < dst_h; dy++) {
        uint64_t cy = cnt_y[dy];
        const uint32_t *src_f = acc_global + (size_t)dy * (size_t)dst_w * 3u;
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
}

typedef struct {
    const TrozoOnda *ts;
    const ResolverPredOnda *rs;
    const uint64_t *offs;
    size_t nc;
    uint64_t inicio;
    uint64_t fin;
    PredEstado ps;
    int fallo;
} SegPredOnda;

static int pred_leer_byte_en(const TrozoOnda *ts, const ResolverPredOnda *rs,
                             const uint64_t *offs, size_t nc, uint64_t pos) {
    for (size_t k = 0; k < nc; k++) {
        uint64_t s0 = offs[k];
        uint64_t s1 = s0 + ts[k].largo;
        if (pos >= s0 && pos < s1) {
            size_t rel = (size_t)(pos - s0);
            if (rel < ts[k].pre_len) return rs[k].pre_bytes ? rs[k].pre_bytes[rel] : -1;
            rel -= ts[k].pre_len;
            return (ts[k].bytes && rel < ts[k].clean_len) ? ts[k].bytes[rel] : -1;
        }
    }
    return -1;
}

static void *trabajo_seg_pred_onda(void *arg) {
    SegPredOnda *sg = arg;
    uint64_t cur = sg->inicio;
    sg->fallo = 0;
    for (size_t k = 0; k < sg->nc && cur < sg->fin; k++) {
        uint64_t s0 = sg->offs[k];
        uint64_t s1 = s0 + sg->ts[k].largo;
        if (s1 <= cur) continue;
        if (s0 >= sg->fin) break;
        uint64_t a = cur > s0 ? cur : s0;
        uint64_t b = sg->fin < s1 ? sg->fin : s1;
        uint64_t rel0 = a - s0;
        uint64_t rel1 = b - s0;
        if (rel0 < (uint64_t)sg->ts[k].pre_len) {
            size_t p0 = (size_t)rel0;
            size_t p1 = rel1 < (uint64_t)sg->ts[k].pre_len ? (size_t)rel1 : sg->ts[k].pre_len;
            if (!sg->rs[k].pre_bytes) {
                sg->fallo = 1;
                return NULL;
            }
            pred_consumir_bytes(&sg->ps, sg->rs[k].pre_bytes + p0, p1 - p0);
        }
        if (rel1 > (uint64_t)sg->ts[k].pre_len && !sg->ps.error) {
            size_t c0 = rel0 > (uint64_t)sg->ts[k].pre_len
                            ? (size_t)(rel0 - sg->ts[k].pre_len)
                            : 0;
            size_t c1 = (size_t)(rel1 - sg->ts[k].pre_len);
            if (!sg->ts[k].bytes || c1 > sg->ts[k].clean_len) {
                sg->fallo = 1;
                return NULL;
            }
            pred_consumir_bytes(&sg->ps, sg->ts[k].bytes + c0, c1 - c0);
        }
        if (sg->ps.error) {
            sg->fallo = 1;
            return NULL;
        }
        cur = b;
    }
    if (cur != sg->fin || sg->ps.error) sg->fallo = 1;
    return NULL;
}

// Camino de un solo pase por oleadas para streams RGB8 con predictor PNG/TIFF.
static int inflar_rgb8_pred_ondas(const uint8_t *src, size_t n, const uint8_t *p, size_t m,
                                  int crudo, int hilos, PredEstado *ps, uint64_t total_esperado,
                                  const uint32_t *cnt_x, const uint32_t *cnt_y, uint8_t *out_rgb) {
    size_t nc_max = (size_t)hilos;
    size_t soltado = 0;
    uint64_t bit_pos = 0;
    uint64_t total = 0;
    uint32_t adler = 1;
    uint32_t adler_esperado = 0;
    uint64_t stream_fila_bytes = (uint64_t)ps->raw_fila_bytes + (ps->es_png ? 1u : 0u);
    uint8_t win[32768];
    uint8_t (*wins)[32768] = NULL;
    Decod *dec_pool[ONDA_HILOS_MAX + 1];
    uint8_t *val_pool[ONDA_HILOS_MAX + 1];
    uint8_t *anillo_pool[ONDA_HILOS_MAX];
    uint8_t *seg_act_pool[ONDA_HILOS_MAX];
    uint8_t *seg_prev_pool[ONDA_HILOS_MAX];
    uint32_t *seg_acc_pool[ONDA_HILOS_MAX];
    size_t seg_acc_cap[ONDA_HILOS_MAX];
    OndaPool pool;
    TrozoOnda ts[ONDA_HILOS_MAX];
    ResolverPredOnda rs[ONDA_HILOS_MAX];
    SegPredOnda segs[ONDA_HILOS_MAX];
    uint64_t offs[ONDA_HILOS_MAX];
    uint64_t fronteras[ONDA_HILOS_MAX + 1];
    uint64_t sync_bytes[ONDA_HILOS_MAX + 1];
    int ventana_ok = 0;
    int visto_final = 0;
    int r = -1;
    size_t k;
    size_t onda_trozo;
    uint64_t est;

    memset(&pool, 0, sizeof pool);
    memset(dec_pool, 0, sizeof dec_pool);
    memset(val_pool, 0, sizeof val_pool);
    memset(anillo_pool, 0, sizeof anillo_pool);
    memset(seg_act_pool, 0, sizeof seg_act_pool);
    memset(seg_prev_pool, 0, sizeof seg_prev_pool);
    memset(seg_acc_pool, 0, sizeof seg_acc_pool);
    memset(seg_acc_cap, 0, sizeof seg_acc_cap);
    memset(ts, 0, sizeof ts);
    memset(rs, 0, sizeof rs);
    memset(segs, 0, sizeof segs);

    if (nc_max > ONDA_HILOS_MAX) nc_max = ONDA_HILOS_MAX;
    if (nc_max < 2 || m < ONDA_MIN_STREAM) return -1;

    // Acota el tamaño de cada tramo para mantener el pico de RAM de la oleada bajo.
    est = total_esperado ? ((uint64_t)m * (6ull << 20)) / total_esperado : (uint64_t)ONDA_TROZO;
    if (est < (256ull << 10)) est = 256ull << 10;
    if (est > (2ull << 20)) est = 2ull << 20;
    onda_trozo = (size_t)est;

    wins = calloc(ONDA_HILOS_MAX, 32768u);
    if (!wins) return -1;
    memset(win, 0, sizeof win);
    memset(ps->fila_prev, 0, (size_t)ps->raw_fila_bytes);
    ps->filtro = 0;
    ps->row_pos = 0;
    ps->sy = 0;
    ps->error = 0;
    ps->calcular_adler = 0;
    onda_pool_inicia(&pool, (int)nc_max);

    while (!visto_final && bit_pos < (uint64_t)m * 8u) {
        size_t byte_ini = (size_t)(bit_pos >> 3);
        size_t resto = (byte_ini < m) ? (m - byte_ini) : 0;
        size_t nc = nc_max;
        uint64_t bit_fin_obj;
        uint64_t bit_fin;
        int ultima_onda;
        size_t nfront;

        if (resto == 0) break;
        if (resto < onda_trozo * 2u) nc = 2;
        if (nc > nc_max) nc = nc_max;
        if (resto / onda_trozo + 1u < nc) nc = resto / onda_trozo + 1u;
        if (nc < 2) nc = 2;

        bit_fin_obj = bit_pos + (uint64_t)nc * (uint64_t)onda_trozo * 8u;
        if (bit_fin_obj > (uint64_t)m * 8u) bit_fin_obj = (uint64_t)m * 8u;
        ultima_onda = bit_fin_obj >= (uint64_t)m * 8u;
        bit_fin = bit_fin_obj;

        nfront = fronteras_onda(&pool, dec_pool, val_pool, p, m, bit_pos,
                                ultima_onda ? bit_fin : bit_fin_obj, nc, fronteras,
                                ultima_onda ? 0 : 1, &bit_fin);
        if (!ultima_onda) {
            if (nfront == 0 || bit_fin <= bit_pos) {
                // Bloque gigante/fijo/almacenado sin frontera cercana a bit_fin_obj:
                // avanzar una oleada en serie hasta la siguiente frontera real y
                // retomar oleadas paralelas en la siguiente iteración.
                nfront = 1;
                fronteras[0] = bit_pos;
                bit_fin = bit_pos + (uint64_t)onda_trozo * 8u;
                if (bit_fin < bit_pos || bit_fin >= (uint64_t)m * 8u) {
                    bit_fin = (uint64_t)m * 8u;
                    ultima_onda = 1;
                }
            } else if (bit_fin >= (uint64_t)m * 8u) {
                ultima_onda = 1;
            }
        }
        if (nfront < 2) {
            if (ultima_onda && resto > onda_trozo * 2u) {
                ultima_onda = 0;
                bit_fin = bit_pos + (uint64_t)onda_trozo * 8u;
                if (bit_fin < bit_pos || bit_fin >= (uint64_t)m * 8u) {
                    bit_fin = (uint64_t)m * 8u;
                    ultima_onda = 1;
                }
            }
            nfront = 1;
            fronteras[0] = bit_pos;
        }
        nc = nfront;

        for (k = 0; k < nc; k++) {
            TrozoOnda *t = &ts[k];
            trozo_onda_liberar(t);
            memset(t, 0, sizeof *t);
            t->src = p;
            t->n = m;
            t->inicio_bits = (k == 0) ? bit_pos : fronteras[k];
            t->fin_bits = (k + 1u < nc) ? fronteras[k + 1u] : (ultima_onda ? 0 : bit_fin);
            t->ultimo = ultima_onda && (k + 1u == nc);
            t->crudo = crudo;
            t->cap = total_esperado > total ? total_esperado - total : 0;
            t->especulativo = (k != 0);
            t->tiene_ventana = ventana_ok;
            t->ventana = ventana_ok ? win : NULL;
            if (!dec_pool[k]) dec_pool[k] = calloc(1, sizeof *dec_pool[k]);
            if (!anillo_pool[k]) anillo_pool[k] = malloc(32768u + ANILLO_CAP);
            t->dec_reuso = dec_pool[k];
            t->anillo_reuso = anillo_pool[k];
        }

        if (nc == 1) {
            if (decodificar_exacto_bytes(&ts[0])) goto salir;
        } else if (lanzar_trozos_onda(&pool, ts, nc)) {
            if (ts[0].fallo) goto salir;
        }

        // Costura en serie de fronteras y ventanas de 32 KB.
        {
            uint64_t prev_fin = bit_pos;
            uint64_t base = total;
            memcpy(wins[0], win, 32768u);
            for (k = 0; k < nc; k++) {
                TrozoOnda *t = &ts[k];
                int skipped = 0;
                if (k > 0 && prev_fin >= t->fin_bits && !t->ultimo && t->fin_bits != 0) {
                    trozo_onda_liberar(t);
                    t->especulativo = 0;
                    t->inicio_bits = prev_fin;
                    t->fin_real = prev_fin;
                    t->largo = 0;
                    t->pre_len = 0;
                    t->clean_len = 0;
                    t->fallo = 0;
                    t->final_visto = 0;
                    skipped = 1;
                } else if (k > 0 && (t->fallo || t->inicio_bits != prev_fin || ts[k - 1u].fallo)) {
                    uint64_t nf = 0;
                    size_t j;
                    int ult = t->ultimo;
                    trozo_onda_liberar(t);
                    t->especulativo = 0;
                    t->inicio_bits = prev_fin;
                    t->tiene_ventana = ventana_ok || base >= 32768u;
                    t->ventana = t->tiene_ventana ? wins[k] : NULL;
                    t->fallo = 0;
                    t->tope = 0;
                    t->final_visto = 0;
                    t->pre_len = 0;
                    t->clean_len = 0;
                    for (j = k + 1u; j < nc; j++) {
                        if (ts[j].inicio_bits > prev_fin) {
                            nf = ts[j].inicio_bits;
                            break;
                        }
                    }
                    if (!nf) {
                        if (!ultima_onda)
                            nf = bit_fin;
                        else
                            ult = 1;
                    }
                    t->fin_bits = nf;
                    t->ultimo = ult;
                    if (decodificar_exacto_bytes(t)) goto salir;
                } else if (t->fallo) {
                    goto salir;
                }
                if (!skipped) {
                    if (!t->final_visto && t->fin_real <= t->inicio_bits) goto salir;
                    if (t->fin_real > (uint64_t)m * 8u) goto salir;
                }
                offs[k] = base;
                if (base > total_esperado || t->largo > total_esperado - base) goto salir;
                base += t->largo;
                if (t->ultimo || t->final_visto) {
                    adler_esperado = t->adler_esperado;
                    visto_final = 1;
                    cola_desde_u16(t, wins[k], win);
                    prev_fin = t->fin_real;
                    for (size_t j = k + 1u; j < nc; j++) trozo_onda_liberar(&ts[j]);
                    nc = k + 1u;
                    break;
                }
                if (k + 1u < nc) {
                    cola_desde_u16(t, wins[k], wins[k + 1u]);
                    if (base < 32768u) goto salir;
                } else {
                    cola_desde_u16(t, wins[k], win);
                }
                prev_fin = t->fin_real;
            }
            if (base >= 32768u) ventana_ok = 1;

            // Resuelve prefijos simbólicos y Adler32 en paralelo.
            for (k = 0; k < nc; k++) {
                rs[k].t = &ts[k];
                rs[k].win = wins[k];
                rs[k].pre_bytes = NULL;
                rs[k].calcular_adler = !crudo;
                rs[k].adler_listo = 0;
                rs[k].adler = 1;
                rs[k].fallo = 0;
            }
            if (nc == 1)
                trabajo_resolver_pred_onda(&rs[0]);
            else
                onda_pool_ejecutar(&pool, trabajo_resolver_pred_onda, rs, sizeof rs[0], 0, (int)nc);

            int todos_listos = 1;
            for (k = 0; k < nc; k++) {
                if (rs[k].fallo) goto salir;
                if (ts[k].pre_len > 0 && !rs[k].pre_bytes) todos_listos = 0;
                if (!crudo && !rs[k].adler_listo) todos_listos = 0;
            }

            // Divide la oleada en filas de sincronía (TIFF: cualquiera; PNG: filtro 0 o 1,
            // que no dependen de la fila anterior) para desfiltrar y reducir en paralelo.
            size_t n_segs = 1;
            sync_bytes[0] = total;
            if (todos_listos && nc > 1 && base > total) {
                uint64_t prev_sync = total;
                for (k = 1; k < nc; k++) {
                    uint64_t s0 = offs[k];
                    uint64_t s1 = s0 + ts[k].largo;
                    uint64_t rem = s0 % stream_fila_bytes;
                    uint64_t cand = rem ? (s0 + stream_fila_bytes - rem) : s0;
                    if (cand <= prev_sync) {
                        uint64_t r2 = prev_sync % stream_fila_bytes;
                        cand = prev_sync + (stream_fila_bytes - r2);
                    }
                    if (!ps->es_png) {
                        if (cand < s1 && cand < base) {
                            sync_bytes[n_segs++] = cand;
                            prev_sync = cand;
                        }
                    } else {
                        for (int intentos = 0; intentos < 32 && cand < s1 && cand < base;
                             intentos++, cand += stream_fila_bytes) {
                            int fb = pred_leer_byte_en(ts, rs, offs, nc, cand);
                            if (fb == 0 || fb == 1) {
                                sync_bytes[n_segs++] = cand;
                                prev_sync = cand;
                                break;
                            }
                            if (fb < 0 || fb > 4) break;
                        }
                    }
                }
            }
            sync_bytes[n_segs] = base;

            if (todos_listos && n_segs > 1) {
                for (size_t s = 0; s < n_segs; s++) {
                    SegPredOnda *sg = &segs[s];
                    uint64_t b0 = sync_bytes[s];
                    uint64_t b1 = sync_bytes[s + 1];
                    int64_t sy0 = (int64_t)(b0 / stream_fila_bytes);
                    int64_t sy1 = (int64_t)((b1 - 1u) / stream_fila_bytes);
                    if (sy0 >= ps->src_h) sy0 = ps->src_h - 1;
                    if (sy1 >= ps->src_h) sy1 = ps->src_h - 1;
                    int dy0 = ps->dy_lut[sy0];
                    int dy1 = ps->dy_lut[sy1];
                    size_t need = (size_t)(dy1 - dy0 + 1) * (size_t)ps->dst_w * 3u;
                    if (need > seg_acc_cap[s]) {
                        uint32_t *na = realloc(seg_acc_pool[s], need * sizeof *na);
                        if (!na) goto salir;
                        seg_acc_pool[s] = na;
                        seg_acc_cap[s] = need;
                    }
                    memset(seg_acc_pool[s], 0, need * sizeof *seg_acc_pool[s]);
                    if (s > 0) {
                        if (!seg_act_pool[s]) seg_act_pool[s] = malloc((size_t)ps->raw_fila_bytes);
                        if (!seg_prev_pool[s]) seg_prev_pool[s] = malloc((size_t)ps->raw_fila_bytes);
                        if (!seg_act_pool[s] || !seg_prev_pool[s]) goto salir;
                    }
                    sg->ts = ts;
                    sg->rs = rs;
                    sg->offs = offs;
                    sg->nc = nc;
                    sg->inicio = b0;
                    sg->fin = b1;
                    sg->fallo = 0;
                    sg->ps = *ps;
                    sg->ps.acc_global = seg_acc_pool[s];
                    sg->ps.dy0 = dy0;
                    sg->ps.calcular_adler = 0;
                    sg->ps.error = 0;
                    if (s > 0) {
                        sg->ps.fila_act = seg_act_pool[s];
                        sg->ps.fila_prev = seg_prev_pool[s];
                        sg->ps.filtro = 0;
                        sg->ps.row_pos = 0;
                        sg->ps.sy = sy0;
                    }
                }
                onda_pool_ejecutar(&pool, trabajo_seg_pred_onda, segs, sizeof segs[0], 0,
                                   (int)n_segs);
                for (size_t s = 0; s < n_segs; s++) {
                    if (segs[s].fallo || segs[s].ps.error) goto salir;
                    int dy0 = segs[s].ps.dy0;
                    int64_t sy1 = (int64_t)((segs[s].fin - 1u) / stream_fila_bytes);
                    if (sy1 >= ps->src_h) sy1 = ps->src_h - 1;
                    int nrows = ps->dy_lut[sy1] - dy0 + 1;
                    uint32_t *dst_f = ps->acc_global + (size_t)dy0 * (size_t)ps->dst_w * 3u;
                    const uint32_t *src_f = seg_acc_pool[s];
                    size_t elems = (size_t)nrows * (size_t)ps->dst_w * 3u;
                    for (size_t i = 0; i < elems; i++) dst_f[i] += src_f[i];
                }
                // Hereda el estado final del último segmento para la siguiente oleada.
                {
                    const PredEstado *ult = &segs[n_segs - 1].ps;
                    ps->filtro = ult->filtro;
                    ps->row_pos = ult->row_pos;
                    ps->sy = ult->sy;
                    if (ult->row_pos > 0) {
                        int64_t llen = ps->es_png ? (ult->row_pos - 1) : ult->row_pos;
                        if (llen > 0) memcpy(ps->fila_act, ult->fila_act, (size_t)llen);
                    }
                    memcpy(ps->fila_prev, ult->fila_prev, (size_t)ps->raw_fila_bytes);
                }
                for (k = 0; k < nc; k++) {
                    if (!crudo) adler = adler32_combinar(adler, rs[k].adler, ts[k].largo);
                    free(rs[k].pre_bytes);
                    rs[k].pre_bytes = NULL;
                    trozo_onda_liberar(&ts[k]);
                }
            } else {
                // Respaldo en serie dentro de la oleada (p. ej. PNG todo Paeth/Up).
                for (k = 0; k < nc; k++) {
                    TrozoOnda *t = &ts[k];
                    ResolverPredOnda *w = &rs[k];
                    if (t->pre_len > 0) {
                        if (w->pre_bytes) {
                            pred_consumir_bytes(ps, w->pre_bytes, t->pre_len);
                            free(w->pre_bytes);
                            w->pre_bytes = NULL;
                        } else {
                            uint8_t tmp[32768];
                            uint64_t hecho = 0;
                            uint32_t ad_pre = 1;
                            const uint16_t *sim = t->anillo16 + 32768;
                            while (hecho < (uint64_t)t->pre_len && !ps->error) {
                                size_t chunk = (size_t)((uint64_t)t->pre_len - hecho);
                                if (chunk > sizeof tmp) chunk = sizeof tmp;
                                resolver_u16_bloque(sim + hecho, tmp, chunk, w->win);
                                if (!crudo) ad_pre = adler32_bloque(ad_pre, tmp, chunk);
                                pred_consumir_bytes(ps, tmp, chunk);
                                hecho += chunk;
                            }
                            if (!crudo) {
                                uint32_t ad_clean =
                                    t->clean_len > 0 ? adler32_bloque(1, t->bytes, t->clean_len)
                                                     : 1u;
                                w->adler = adler32_combinar(ad_pre, ad_clean, t->clean_len);
                                w->adler_listo = 1;
                            }
                        }
                    }
                    if (t->clean_len > 0 && !ps->error)
                        pred_consumir_bytes(ps, t->bytes, t->clean_len);
                    if (ps->error) goto salir;
                    if (!crudo) {
                        if (!w->adler_listo) goto salir;
                        adler = adler32_combinar(adler, w->adler, t->largo);
                    }
                    trozo_onda_liberar(t);
                }
            }
            total = base;
            bit_pos = prev_fin;
        }

        if (!crudo && n >= (64u << 20)) {
            size_t cur = (size_t)(p - src) + (size_t)(bit_pos >> 3);
            if (cur > soltado) {
                soltar_src_apple(src, n, soltado, cur);
                soltado = cur;
            }
        }
        if (ultima_onda || visto_final) break;
        if ((size_t)(bit_pos >> 3) <= byte_ini) goto salir;
    }

    if (total != total_esperado || ps->sy != ps->src_h || ps->row_pos != 0 || ps->error)
        goto salir;
    if (!crudo && adler != adler_esperado) goto salir;

    pred_volcar_salida(ps->dst_w, ps->dst_h, ps->acc_global, cnt_x, cnt_y, out_rgb);
    r = 0;

salir:
    onda_pool_destruir(&pool);
    for (k = 0; k < ONDA_HILOS_MAX; k++) {
        free(rs[k].pre_bytes);
        rs[k].pre_bytes = NULL;
        trozo_onda_liberar(&ts[k]);
        free(anillo_pool[k]);
        free(seg_act_pool[k]);
        free(seg_prev_pool[k]);
        free(seg_acc_pool[k]);
    }
    for (k = 0; k < ONDA_HILOS_MAX + 1u; k++) {
        if (dec_pool[k]) {
            free(dec_pool[k]->marcas);
            free(dec_pool[k]);
        }
        free(val_pool[k]);
    }
    free(wins);
    return r;
}

int inflar_paralelo_rgb8_pred_reducir(const uint8_t *src, size_t n, int crudo, int hilos,
                                      int64_t src_w, int64_t src_h, int predictor,
                                      int dst_w, int dst_h, uint8_t *out_rgb) {
    if (predictor == 0 || predictor == 1)
        return inflar_paralelo_rgb8_reducir(src, n, crudo, hilos, src_w, src_h, dst_w, dst_h,
                                            out_rgb);
    if (predictor != 2 && !(predictor >= 10 && predictor <= 15)) return -1;
    if (!src || !out_rgb || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return -1;
    if (dst_w > 65535 || dst_h > 65535) return -1;
    uint64_t max_bx = (uint64_t)src_w / (uint64_t)dst_w + 2u;
    uint64_t max_by = (uint64_t)src_h / (uint64_t)dst_h + 2u;
    if (max_bx > 4096u || max_by > 4096u || max_bx * max_by * 255u > UINT32_MAX) return -1;
    if ((uint64_t)src_w > UINT64_MAX / 3u) return -1;
    uint64_t raw_fila_bytes = (uint64_t)src_w * 3u;
    if (raw_fila_bytes > PRED_MAX_FILA) return -1;
    int es_png = predictor >= 10;
    uint64_t stream_fila_bytes = raw_fila_bytes + (es_png ? 1u : 0u);
    if ((uint64_t)src_h > UINT64_MAX / stream_fila_bytes) return -1;
    uint64_t total_esperado = stream_fila_bytes * (uint64_t)src_h;

    const uint8_t *p = src;
    size_t m = n;
    if (!crudo && cabecera_zlib(&p, &m)) return -1;

    uint16_t *dx_lut = malloc((size_t)src_w * sizeof *dx_lut);
    uint16_t *dy_lut = malloc((size_t)src_h * sizeof *dy_lut);
    uint32_t *cnt_x = calloc((size_t)dst_w, sizeof *cnt_x);
    uint32_t *cnt_y = calloc((size_t)dst_h, sizeof *cnt_y);
    int64_t *dx_end = malloc((size_t)dst_w * sizeof *dx_end);
    uint32_t *acc_global = calloc((size_t)dst_h * (size_t)dst_w * 3u, sizeof *acc_global);
    uint8_t *fila_act = malloc((size_t)raw_fila_bytes);
    uint8_t *fila_prev = calloc((size_t)raw_fila_bytes, 1);
    int res = -1;

    if (!dx_lut || !dy_lut || !cnt_x || !cnt_y || !dx_end || !acc_global ||
        !fila_act || !fila_prev)
        goto fin_pred;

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
    {
        int64_t acum = 0;
        for (int dx = 0; dx < dst_w; dx++) {
            acum += cnt_x[dx];
            dx_end[dx] = acum;
        }
    }

    PredEstado ps;
    memset(&ps, 0, sizeof ps);
    ps.src_w = src_w;
    ps.src_h = src_h;
    ps.dst_w = dst_w;
    ps.dst_h = dst_h;
    ps.es_png = es_png;
    ps.raw_fila_bytes = (int64_t)raw_fila_bytes;
    ps.fila_act = fila_act;
    ps.fila_prev = fila_prev;
    ps.acc_global = acc_global;
    ps.dx_lut = dx_lut;
    ps.dx_end = dx_end;
    ps.dy_lut = dy_lut;

    if (hilos > 1 && m >= ONDA_MIN_STREAM) {
        if (inflar_rgb8_pred_ondas(src, n, p, m, crudo, hilos, &ps, total_esperado,
                                   cnt_x, cnt_y, out_rgb) == 0) {
            res = 0;
            goto fin_pred;
        }
    }

    // Respaldo secuencial en streaming con los mismos dos búferes de fila.
    memset(acc_global, 0, (size_t)dst_h * (size_t)dst_w * 3u * sizeof *acc_global);
    memset(fila_prev, 0, (size_t)raw_fila_bytes);
    ps.filtro = 0;
    ps.row_pos = 0;
    ps.sy = 0;
    ps.adler = 1;
    ps.calcular_adler = !crudo;
    ps.error = 0;
    {
        Tramo t_seq;
        memset(&t_seq, 0, sizeof t_seq);
        t_seq.src = p;
        t_seq.n = m;
        t_seq.cap = total_esperado;
        t_seq.inicio_bits = 0;
        t_seq.fin_bits = 0;
        t_seq.ultimo = 1;
        t_seq.crudo = crudo;
        t_seq.fase = 3;
        t_seq.consumir = pred_consumir_cb;
        t_seq.consumir_ctx = &ps;
        if (decodificar_tramo(&t_seq) == 0 && t_seq.largo == total_esperado &&
            ps.sy == src_h && ps.row_pos == 0 && !ps.error &&
            (crudo || ps.adler == t_seq.adler_esperado)) {
            pred_volcar_salida(dst_w, dst_h, acc_global, cnt_x, cnt_y, out_rgb);
            res = 0;
        }
    }

fin_pred:
    // ps.fila_act/ps.fila_prev pudieron intercambiarse; liberamos los originales.
    free(fila_prev);
    free(fila_act);
    free(acc_global);
    free(dx_end);
    free(cnt_y);
    free(cnt_x);
    free(dy_lut);
    free(dx_lut);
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
