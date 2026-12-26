// Pruebas del inflador de Anacleto.
//
// Se compilan y ejecutan con:
//   cc -std=c11 -Wall -Wextra -O2 -I include -I src -DANACLETO_PRUEBAS \
//      pruebas/test_inflar.c src/inflar.c -pthread -o prueba_inflar
//   ./prueba_inflar
//
// Los vectores "conocidos" van como cadenas de bits comentadas: el primer
// carácter es el primer bit del stream y se empaqueta en el bit 0 de cada byte.
// El stream grande lo genera un compresor de prueba propio (bloques fijos con
// copias LZ77 y bloques almacenados) para comparar la versión secuencial con la
// paralela.
//
// Las copias LZ77 se prueban además una a una (anacleto_copiar, expuesto con
// ANACLETO_PRUEBAS) contra una referencia byte a byte sin optimizar, en todos
// los casos especiales: distancias 1..8, largos cortos, solapamientos y cruce
// del inicio del tramo con la ventana anterior.

#ifndef ANACLETO_PRUEBAS
#define ANACLETO_PRUEBAS 1
#endif

#include "inflar.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fallos;

#define COMPROBAR(cond, ...)                            \
    do {                                                \
        if (!(cond)) {                                  \
            fallos++;                                   \
            printf("FALLO %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
        }                                               \
    } while (0)

// ------------------------------------------------------------------ utilidades

// Empaqueta una cadena de bits en bytes; devuelve el número de bytes.
static size_t empaquetar(const char *bits, uint8_t *dst) {
    size_t n = strlen(bits), i;
    memset(dst, 0, (n + 7) / 8);
    for (i = 0; i < n; i++)
        if (bits[i] == '1') dst[i / 8] |= (uint8_t)(1u << (i % 8));
    return (n + 7) / 8;
}

static uint32_t adler(const uint8_t *p, size_t n) {
    uint32_t a = 1, b = 0;
    size_t i;
    for (i = 0; i < n; i++) {
        a = (a + p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

// ------------------------------------------------------------------ vectores conocidos

// Bloque almacenado: BFINAL=1, BTYPE=00, LEN=5, NLEN=~5, "Hola\n".
static const uint8_t VEC_ALMACENADO[] = {0x01, 0x05, 0x00, 0xfa, 0xff, 'H', 'o', 'l', 'a', '\n'};

// Bloque fijo: BFINAL=1, BTYPE=01, literal 'A' (01110001), fin de bloque (7 ceros).
static const char VEC_FIJO_A[] = "1" "10" "01110001" "0000000";

// Bloque fijo: 'A' y una copia de 5 bytes a distancia 1 (AAAAA), fin de bloque.
static const char VEC_FIJO_AAAAAA[] = "1" "10" "01110001" "0000011" "00000" "0000000";

// Bloque fijo con una distancia imposible: 'A' y copia de 3 a distancia 2.
static const char VEC_FIJO_DIST_MALA[] = "1" "10" "01110001" "0000001" "00001" "0000000";

// Bloque dinámico: HLIT=257, HDIST=1 y tabla de longitudes {18:1, 0:2, 1:2}.
// Longitudes: 'A'=1 y fin de bloque=1 (las demás, 0). Datos: 'A' y fin de bloque.
static const char VEC_DINAMICO_A[] =
    "1" "01" "00000" "00000" "0111"
    "000" "000" "100" "010" "000" "000" "000" "000" "000"
    "000" "000" "000" "000" "000" "000" "000" "000" "010"
    "0" "0110110"  // 18: 65 ceros
    "11"           //  1: longitud de 'A'
    "0" "1111111"  // 18: 138 ceros
    "0" "1001010"  // 18: 52 ceros
    "11"           //  1: longitud del fin de bloque
    "10"           //  0: longitud sobrante del alfabeto de distancias
    "0" "1";       // datos: 'A' y fin de bloque

// Envoltorio zlib del bloque fijo anterior: cabecera 0x78 0x01 y adler de "A".
static const uint8_t VEC_ZLIB_A[] = {0x78, 0x01, 0x73, 0x04, 0x00, 0x00, 0x42, 0x00, 0x42};

// ------------------------------------------------------------------ pruebas

static void prueba_vectores(void) {
    uint8_t sal[64];
    uint8_t bits[64];
    size_t nb;
    ptrdiff_t r;

    r = inflar(VEC_ALMACENADO, sizeof VEC_ALMACENADO, sal, sizeof sal, 1);
    COMPROBAR(r == 5 && memcmp(sal, "Hola\n", 5) == 0, "almacenado: %td", r);

    nb = empaquetar(VEC_FIJO_A, bits);
    r = inflar(bits, nb, sal, sizeof sal, 1);
    COMPROBAR(r == 1 && sal[0] == 'A', "fijo literal: %td", r);

    nb = empaquetar(VEC_FIJO_AAAAAA, bits);
    r = inflar(bits, nb, sal, sizeof sal, 1);
    COMPROBAR(r == 6 && memcmp(sal, "AAAAAA", 6) == 0, "fijo con copia: %td", r);

    nb = empaquetar(VEC_DINAMICO_A, bits);
    r = inflar(bits, nb, sal, sizeof sal, 1);
    COMPROBAR(r == 1 && sal[0] == 'A', "dinámico: %td", r);

    r = inflar(VEC_ZLIB_A, sizeof VEC_ZLIB_A, sal, sizeof sal, 0);
    COMPROBAR(r == 1 && sal[0] == 'A', "zlib: %td", r);

    // Stream pequeño por el camino paralelo: delega en el secuencial.
    nb = empaquetar(VEC_FIJO_A, bits);
    r = inflar_paralelo(bits, nb, sal, sizeof sal, 1, 8);
    COMPROBAR(r == 1 && sal[0] == 'A', "paralelo pequeño: %td", r);
}

static void prueba_errores(void) {
    uint8_t sal[64];
    uint8_t env[16];
    uint8_t bits[64];
    size_t nb;

    memcpy(env, VEC_ZLIB_A, sizeof VEC_ZLIB_A);
    env[8] ^= 1;  // adler corrupto
    COMPROBAR(inflar(env, sizeof VEC_ZLIB_A, sal, sizeof sal, 0) == -1, "adler corrupto");
    env[8] ^= 1;
    COMPROBAR(inflar(env, sizeof VEC_ZLIB_A - 1, sal, sizeof sal, 0) == -1, "truncado");
    env[0] = 0x79;
    COMPROBAR(inflar(env, sizeof VEC_ZLIB_A, sal, sizeof sal, 0) == -1, "CM inválido");
    env[0] = 0x78;
    env[1] = 0x20;  // FDICT
    COMPROBAR(inflar(env, sizeof VEC_ZLIB_A, sal, sizeof sal, 0) == -1, "FDICT");

    COMPROBAR(inflar(VEC_ALMACENADO, sizeof VEC_ALMACENADO, sal, 4, 1) == -1, "capacidad corta");

    // LEN y NLEN no se complementan.
    {
        static const uint8_t malo[] = {0x01, 0x05, 0x00, 0x00, 0x00, 'H', 'o', 'l', 'a', '\n'};
        COMPROBAR(inflar(malo, sizeof malo, sal, sizeof sal, 1) == -1, "LEN/NLEN");
    }

    // Distancia mayor que lo ya producido.
    nb = empaquetar(VEC_FIJO_DIST_MALA, bits);
    COMPROBAR(inflar(bits, nb, sal, sizeof sal, 1) == -1, "distancia imposible");

    // Bloque fijo truncado.
    nb = empaquetar(VEC_FIJO_A, bits);
    COMPROBAR(inflar(bits, nb - 1, sal, sizeof sal, 1) == -1, "fijo truncado");
}

// ------------------------------------------------------------------ copias LZ77

// Referencia sin optimizar: expande la repetición byte a byte, como manda
// LZ77. 'd' ya tiene 'dist' bytes válidos delante y 'pos' es su posición en el
// tramo; 'previa' es la ventana de 32 KB anterior al tramo.
static void copiar_referencia(uint8_t *d, unsigned dist, unsigned largo, uint64_t pos,
                              const uint8_t *previa) {
    unsigned i;
    for (i = 0; i < largo; i++) {
        int64_t f = (int64_t)pos + (int64_t)i - (int64_t)dist;
        if (f < 0) d[i] = previa[32768 + f];
        else d[i] = d[(ptrdiff_t)i - (ptrdiff_t)dist];
    }
}

// Copia con los atajos del inflador contra la referencia byte a byte, en todos
// los casos especiales: dist 1, 2, 3, 5, 6, 7, 8, 9, potencias y tamaños raros,
// largos cortos y largos, y posiciones que hacen que la copia cruce o no el
// inicio del tramo.
static void prueba_copias(void) {
    static const unsigned distancias[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 15,
                                          16, 17, 31, 32, 33, 64, 100, 255, 256, 257,
                                          1000, 32768};
    static const unsigned largos[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 15, 16, 17,
                                      31, 32, 33, 64, 100, 128, 257, 258};
    static const uint64_t posiciones[] = {0, 1, 7, 8, 9, 100, 1000, 32768};
    const size_t PREFIJO = 32768, CAP = 32768 + 512;
    uint8_t *buf = malloc(CAP);
    uint8_t *ref = malloc(CAP);
    uint8_t *previa = malloc(PREFIJO);
    size_t pd, pl, pp;
    if (!buf || !ref || !previa) {
        COMPROBAR(0, "sin memoria (copias)");
        free(buf);
        free(ref);
        free(previa);
        return;
    }
    for (pd = 0; pd < sizeof distancias / sizeof distancias[0]; pd++) {
        for (pl = 0; pl < sizeof largos / sizeof largos[0]; pl++) {
            for (pp = 0; pp < sizeof posiciones / sizeof posiciones[0]; pp++) {
                unsigned dist = distancias[pd], largo = largos[pl];
                uint64_t pos = posiciones[pp];
                size_t i;
                if (dist > PREFIJO) continue;
                // el mismo estado inicial en los dos buffers
                for (i = 0; i < CAP; i++) buf[i] = ref[i] = (uint8_t)(i * 131 + 7);
                for (i = 0; i < PREFIJO; i++) previa[i] = (uint8_t)(i * 17 + 3);
                anacleto_copiar(buf + PREFIJO, dist, largo, pos, previa);
                copiar_referencia(ref + PREFIJO, dist, largo, pos, previa);
                COMPROBAR(memcmp(buf + PREFIJO, ref + PREFIJO, largo) == 0,
                          "copiar dist=%u largo=%u pos=%llu", dist, largo,
                          (unsigned long long)pos);
            }
        }
    }
    free(buf);
    free(ref);
    free(previa);
}

// ------------------------------------------------------------------ compresor de prueba

typedef struct {
    uint8_t *dst;
    size_t n, cap;
    uint64_t bits;
    int nbits;
    int desbordado;
} Escritor;

static void esc_bits(Escritor *e, uint32_t v, int n) {
    e->bits |= (uint64_t)v << e->nbits;
    e->nbits += n;
    while (e->nbits >= 8) {
        if (e->n < e->cap) e->dst[e->n++] = (uint8_t)e->bits;
        else e->desbordado = 1;
        e->bits >>= 8;
        e->nbits -= 8;
    }
}

// Código Huffman MSB-first.
static void esc_huff(Escritor *e, uint32_t codigo, int n) {
    int i;
    for (i = n - 1; i >= 0; i--) esc_bits(e, (codigo >> i) & 1u, 1);
}

static void esc_cerrar(Escritor *e) {
    if (e->nbits) {
        if (e->n < e->cap) e->dst[e->n++] = (uint8_t)e->bits;
        else e->desbordado = 1;
        e->bits = 0;
        e->nbits = 0;
    }
}

static void esc_literal_fijo(Escritor *e, unsigned s) {
    if (s < 144) esc_huff(e, 0x30 + s, 8);
    else if (s < 256) esc_huff(e, 0x190 + (s - 144), 9);
    else if (s < 280) esc_huff(e, s - 256, 7);
    else esc_huff(e, 0xC0 + (s - 280), 8);
}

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

// Cabecera de un bloque dinámico con tablas fijas: 286 símbolos de 9 bits
// (literales, longitudes y fin de bloque) y 30 distancias de 5 bits. La tabla
// de longitudes usa solo dos símbolos, {5:1, 9:1}, y es completa.
static void esc_dinamico_inicio(Escritor *e) {
    static const uint8_t triples[10] = {0, 0, 0, 0, 0, 0, 1, 0, 0, 1};  // 9→1, 5→1
    int i;
    esc_bits(e, 0, 1);   // BFINAL
    esc_bits(e, 2, 2);   // BTYPE = 10
    esc_bits(e, 29, 5);  // HLIT = 286 - 257
    esc_bits(e, 29, 5);  // HDIST = 30 - 1
    esc_bits(e, 6, 4);   // HCLEN = 10 - 4
    for (i = 0; i < 10; i++) esc_bits(e, triples[i], 3);
    for (i = 0; i < 286; i++) esc_huff(e, 1, 1);  // longitud 9
    for (i = 0; i < 30; i++) esc_huff(e, 0, 1);   // longitud 5
}

// Símbolo con la tabla dinámica anterior: literal o longitud, 9 bits.
static void esc_literal_din(Escritor *e, unsigned s) {
    esc_huff(e, s, 9);
}

static void esc_match_din(Escritor *e, unsigned largo, unsigned dist) {
    int i;
    for (i = 28; i >= 0; i--)
        if ((unsigned)LARGO_BASE[i] <= largo) break;
    esc_literal_din(e, 257 + (unsigned)i);
    if (LARGO_EXTRA[i]) esc_bits(e, largo - LARGO_BASE[i], LARGO_EXTRA[i]);
    for (i = 29; i >= 0; i--)
        if ((unsigned)DIST_BASE[i] <= dist) break;
    esc_huff(e, (uint32_t)i, 5);
    if (DIST_EXTRA[i]) esc_bits(e, dist - DIST_BASE[i], DIST_EXTRA[i]);
}

static uint32_t hash3(const uint8_t *p) {
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
    return (v * 2654435761u) >> 16;
}

// Comprime 'src' con bloques dinámicos (copias LZ77 por hash de 3 bytes) y un
// bloque almacenado cada 32 KB: así el stream grande tiene fronteras fuertes
// y copias que cruzan los tramos.
static size_t comprimir_prueba(const uint8_t *src, size_t n, uint8_t *dst, size_t cap) {
    Escritor e = {dst, 0, cap, 0, 0, 0};
    int32_t *cabeza = malloc(((size_t)1 << 16) * sizeof *cabeza);
    size_t i = 0, proximo_almacen = 0;
    size_t j;
    if (!cabeza) return 0;
    for (j = 0; j < ((size_t)1 << 16); j++) cabeza[j] = -1;
    while (i < n && !e.desbordado) {
        if (i >= proximo_almacen) {
            size_t m = n - i < 8192 ? n - i : 8192;
            esc_bits(&e, 0, 1);
            esc_bits(&e, 0, 2);
            esc_cerrar(&e);
            esc_bits(&e, (uint32_t)m, 16);
            esc_bits(&e, (uint32_t)(~m) & 0xffffu, 16);
            for (j = 0; j < m; j++) esc_bits(&e, src[i + j], 8);
            i += m;
            proximo_almacen = i + 32768;
            continue;
        }
        {
            size_t fin = i + 32768;
            if (fin > n) fin = n;
            esc_dinamico_inicio(&e);
            while (i < fin) {
                size_t mejor = 0;
                unsigned mejor_dist = 0;
                if (i + 3 <= n) {
                    uint32_t h = hash3(src + i);
                    int32_t cand = cabeza[h];
                    if (cand >= 0 && i - (size_t)cand <= 32768) {
                        size_t max = n - i < 258 ? n - i : 258;
                        size_t k = 0;
                        while (k < max && src[(size_t)cand + k] == src[i + k]) k++;
                        if (k >= (size_t)3) {
                            mejor = k;
                            mejor_dist = (unsigned)(i - (size_t)cand);
                        }
                    }
                    cabeza[h] = (int32_t)i;
                }
                if (mejor >= (size_t)3) {
                    size_t k;
                    esc_match_din(&e, (unsigned)mejor, mejor_dist);
                    for (k = 1; k < mejor && i + k + 3 <= n; k++)
                        cabeza[hash3(src + i + k)] = (int32_t)(i + k);
                    i += mejor;
                } else {
                    esc_literal_din(&e, src[i]);
                    i++;
                }
            }
            esc_literal_din(&e, 256);
        }
    }
    // Bloque final vacío.
    esc_bits(&e, 1, 1);
    esc_bits(&e, 1, 2);
    esc_literal_fijo(&e, 256);
    esc_cerrar(&e);
    free(cabeza);
    return e.desbordado ? 0 : e.n;
}

// Stream de solo bloques almacenados.
static size_t comprimir_almacenado(const uint8_t *src, size_t n, uint8_t *dst, size_t cap) {
    size_t i = 0, o = 0;
    while (i < n) {
        size_t m = n - i > 65535 ? 65535 : n - i;
        int final = (i + m == n);
        if (o + 5 + m > cap) return 0;
        dst[o++] = final ? 1 : 0;
        dst[o++] = (uint8_t)m;
        dst[o++] = (uint8_t)(m >> 8);
        dst[o++] = (uint8_t)(~m & 0xff);
        dst[o++] = (uint8_t)((~m >> 8) & 0xff);
        memcpy(dst + o, src + i, m);
        o += m;
        i += m;
    }
    return o;
}

// Datos deterministas con repeticiones locales y lejanas.
static void datos_prueba(uint8_t *p, size_t n) {
    uint32_t x = 2463534242u;
    size_t i;
    for (i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        if (i >= 4096 && (x & 7u) < 3u) p[i] = p[i - 1 - (x % 2048)];
        else if (i >= 33000 && (x & 31u) == 0) p[i] = p[i - 32768 + (x % 64)];
        else p[i] = (uint8_t)(x >> 13);
    }
}

#define N_GRANDE (((size_t)8) << 20)

static void prueba_grande(void) {
    size_t n = N_GRANDE;
    size_t cap = n + n / 4 + 65536;
    uint8_t *datos = malloc(n);
    uint8_t *comp = malloc(cap);
    uint8_t *sal1 = malloc(n);
    uint8_t *sal2 = malloc(n);
    size_t nc;
    ptrdiff_t r1;
    int h;
    if (!datos || !comp || !sal1 || !sal2) {
        COMPROBAR(0, "sin memoria");
        free(datos);
        free(comp);
        free(sal1);
        free(sal2);
        return;
    }
    datos_prueba(datos, n);
    nc = comprimir_prueba(datos, n, comp, cap);
    COMPROBAR(nc > 0 && nc < cap, "compresor de prueba: %zu", nc);
    if (nc == 0) {
        free(datos);
        free(comp);
        free(sal1);
        free(sal2);
        return;
    }
    r1 = inflar(comp, nc, sal1, n, 1);
    COMPROBAR(r1 == (ptrdiff_t)n && memcmp(sal1, datos, n) == 0, "grande secuencial: %td", r1);
    for (h = 2; h <= 8; h *= 2) {
        memset(sal2, 0, n);
        COMPROBAR(inflar_paralelo(comp, nc, sal2, n, 1, h) == r1 && memcmp(sal1, sal2, n) == 0,
                  "grande paralelo con %d hilos", h);
    }
    // Con envoltorio zlib (y adler malo).
    {
        uint8_t *env = malloc(nc + 6);
        if (env) {
            uint32_t a = adler(datos, n);
            env[0] = 0x78;
            env[1] = 0x9c;
            memcpy(env + 2, comp, nc);
            env[2 + nc] = (uint8_t)(a >> 24);
            env[3 + nc] = (uint8_t)(a >> 16);
            env[4 + nc] = (uint8_t)(a >> 8);
            env[5 + nc] = (uint8_t)a;
            r1 = inflar(env, nc + 6, sal1, n, 0);
            COMPROBAR(r1 == (ptrdiff_t)n && memcmp(sal1, datos, n) == 0, "grande zlib secuencial: %td", r1);
            memset(sal2, 0, n);
            COMPROBAR(inflar_paralelo(env, nc + 6, sal2, n, 0, 4) == r1 && memcmp(sal1, sal2, n) == 0,
                      "grande zlib paralelo");
            env[5 + nc] ^= 1;
            COMPROBAR(inflar(env, nc + 6, sal1, n, 0) == -1, "grande zlib adler malo");
            COMPROBAR(inflar_paralelo(env, nc + 6, sal1, n, 0, 4) == -1, "grande zlib paralelo adler malo");
            free(env);
        }
    }
    // Truncado y capacidad corta.
    COMPROBAR(inflar(comp, nc / 2, sal1, n, 1) == -1, "grande truncado");
    COMPROBAR(inflar_paralelo(comp, nc / 2, sal1, n, 1, 4) == -1, "grande truncado paralelo");
    COMPROBAR(inflar_paralelo(comp, nc, sal1, n - 1, 1, 4) == -1, "grande capacidad corta");
    free(datos);
    free(comp);
    free(sal1);
    free(sal2);
}

static void prueba_almacenado_grande(void) {
    size_t n = ((size_t)5) << 20;
    size_t cap = n + 1024;
    uint8_t *datos = malloc(n);
    uint8_t *comp = malloc(cap);
    uint8_t *sal = malloc(n);
    size_t nc;
    int h;
    if (!datos || !comp || !sal) {
        COMPROBAR(0, "sin memoria");
        free(datos);
        free(comp);
        free(sal);
        return;
    }
    datos_prueba(datos, n);
    nc = comprimir_almacenado(datos, n, comp, cap);
    COMPROBAR(nc > 0, "almacenado comprimido: %zu", nc);
    COMPROBAR(inflar(comp, nc, sal, n, 1) == (ptrdiff_t)n && memcmp(sal, datos, n) == 0,
              "almacenado grande");
    for (h = 2; h <= 8; h *= 2) {
        memset(sal, 0, n);
        COMPROBAR(inflar_paralelo(comp, nc, sal, n, 1, h) == (ptrdiff_t)n && memcmp(sal, datos, n) == 0,
                  "almacenado paralelo con %d hilos", h);
    }
    free(datos);
    free(comp);
    free(sal);
}

// Bloques Huffman a los dos lados de un bloque almacenado: el almacenado
// avanza 'p' en crudo y el refill siguiente no debe arrastrar bits viejos.
static void prueba_almacenado_entre_bloques(void) {
    uint8_t comp[4096];
    uint8_t sal[1024];
    uint8_t esperado[1024];
    Escritor e = {comp, 0, sizeof comp, 0, 0, 0};
    size_t ne = 0, i;
    ptrdiff_t r;

    esc_bits(&e, 0, 1);  // BFINAL = 0
    esc_bits(&e, 1, 2);  // BTYPE = 01 (fijo)
    for (i = 0; i < 200; i++) {
        esc_literal_fijo(&e, 'A');
        esperado[ne++] = 'A';
    }
    esc_literal_fijo(&e, 256);

    esc_bits(&e, 0, 1);  // BFINAL = 0
    esc_bits(&e, 0, 2);  // BTYPE = 00 (almacenado)
    esc_cerrar(&e);     // LEN/NLEN van alineados al byte
    esc_bits(&e, 300, 16);
    esc_bits(&e, (uint32_t)(~300u) & 0xffffu, 16);
    for (i = 0; i < 300; i++) {
        esc_bits(&e, 's', 8);
        esperado[ne++] = 's';
    }

    esc_bits(&e, 1, 1);  // BFINAL = 1
    esc_bits(&e, 1, 2);  // BTYPE = 01 (fijo)
    for (i = 0; i < 100; i++) {
        esc_literal_fijo(&e, 'B');
        esperado[ne++] = 'B';
    }
    esc_literal_fijo(&e, 256);
    esc_cerrar(&e);

    r = inflar(comp, e.n, sal, sizeof sal, 1);
    COMPROBAR(r == (ptrdiff_t)ne && memcmp(sal, esperado, ne) == 0,
              "almacenado entre bloques: %td", r);
    memset(sal, 0, sizeof sal);
    r = inflar_paralelo(comp, e.n, sal, sizeof sal, 1, 4);
    COMPROBAR(r == (ptrdiff_t)ne && memcmp(sal, esperado, ne) == 0,
              "almacenado entre bloques paralelo: %td", r);
}

// Datos con tramos de periodo corto (copias de distancia 1..9, 16, 17 y 100,
// los casos especiales de copiar_match) mezclados con tramos variados para que
// el stream comprimido pase de 4 MB y se use el camino paralelo.
static void datos_periodicos(uint8_t *p, size_t n) {
    static const unsigned periodos[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 16, 17, 100};
    const unsigned nper = (unsigned)(sizeof periodos / sizeof periodos[0]);
    size_t i = 0;
    unsigned k = 0;
    while (i < n) {
        unsigned per = periodos[k++ % nper];
        size_t m = n - i < 65536 ? n - i : 65536;
        size_t j;
        for (j = 0; j < m && j < 4096; j++) p[i + j] = (uint8_t)((j % per) * 2 + 1);
        for (; j < m; j++) p[i + j] = (uint8_t)((j * 2654435761u) >> 13);
        i += m;
    }
}

static void prueba_periodos(void) {
    size_t n = ((size_t)8) << 20;
    size_t cap = n + n / 4 + 65536;
    uint8_t *datos = malloc(n);
    uint8_t *comp = malloc(cap);
    uint8_t *sal = malloc(n);
    size_t nc;
    int h;
    if (!datos || !comp || !sal) {
        COMPROBAR(0, "sin memoria (periodos)");
        free(datos);
        free(comp);
        free(sal);
        return;
    }
    datos_periodicos(datos, n);
    nc = comprimir_prueba(datos, n, comp, cap);
    COMPROBAR(nc > 0 && nc < cap, "compresor de prueba (periodos): %zu", nc);
    if (nc) {
        COMPROBAR(inflar(comp, nc, sal, n, 1) == (ptrdiff_t)n && memcmp(sal, datos, n) == 0,
                  "periodos secuencial");
        for (h = 2; h <= 8; h *= 2) {
            memset(sal, 0, n);
            COMPROBAR(inflar_paralelo(comp, nc, sal, n, 1, h) == (ptrdiff_t)n &&
                          memcmp(sal, datos, n) == 0,
                      "periodos paralelo con %d hilos", h);
        }
    }
    free(datos);
    free(comp);
    free(sal);
}

static uint8_t paeth_ref(int a, int b, int c) {
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    if (pb <= pc) return (uint8_t)b;
    return (uint8_t)c;
}

static void reducir_ref(const uint8_t *img, int w, int h, int dw, int dh, uint8_t *out) {
    for (int dy = 0; dy < dh; dy++) {
        for (int dx = 0; dx < dw; dx++) {
            uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int y = 0; y < h; y++) {
                if ((int)((uint64_t)y * (uint64_t)dh / (uint64_t)h) != dy) continue;
                for (int x = 0; x < w; x++) {
                    if ((int)((uint64_t)x * (uint64_t)dw / (uint64_t)w) != dx) continue;
                    const uint8_t *p = img + ((size_t)y * (size_t)w + (size_t)x) * 3u;
                    sr += p[0];
                    sg += p[1];
                    sb += p[2];
                    cnt++;
                }
            }
            uint8_t *q = out + ((size_t)dy * (size_t)dw + (size_t)dx) * 3u;
            q[0] = (uint8_t)((sr + cnt / 2) / cnt);
            q[1] = (uint8_t)((sg + cnt / 2) / cnt);
            q[2] = (uint8_t)((sb + cnt / 2) / cnt);
        }
    }
}

static void prueba_rgb8_pred(void) {
    const int w = 137, h = 89, dw = 17, dh = 11;
    size_t row_b = (size_t)w * 3u;
    size_t img_b = row_b * (size_t)h;
    uint8_t *img = malloc(img_b);
    uint8_t *ref = malloc((size_t)dw * (size_t)dh * 3u);
    uint8_t *got = malloc((size_t)dw * (size_t)dh * 3u);
    uint8_t *raw = malloc((row_b + 1u) * (size_t)h);
    uint8_t *comp = malloc((row_b + 1u) * (size_t)h + 1024u);
    uint8_t *prev = calloc(row_b, 1);
    if (!img || !ref || !got || !raw || !comp || !prev) {
        COMPROBAR(0, "sin memoria (rgb8_pred)");
        goto fin;
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *p = img + ((size_t)y * (size_t)w + (size_t)x) * 3u;
            p[0] = (uint8_t)((x * 17 + y * 31) & 0xFF);
            p[1] = (uint8_t)((x * 5 + y * 73 + 19) & 0xFF);
            p[2] = (uint8_t)((x * 41 ^ y * 13) & 0xFF);
        }
    reducir_ref(img, w, h, dw, dh, ref);

    // Predictor 1 (sin predictor), 2 (TIFF), 12 (PNG Up) y 15 (filtros 0..4 mezclados).
    int preds[4] = {1, 2, 12, 15};
    for (int pi = 0; pi < 4; pi++) {
        int pred = preds[pi];
        size_t rn = 0;
        memset(prev, 0, row_b);
        for (int y = 0; y < h; y++) {
            const uint8_t *src = img + (size_t)y * row_b;
            if (pred == 1) {
                memcpy(raw + rn, src, row_b);
                rn += row_b;
            } else if (pred == 2) {
                for (size_t i = 0; i < row_b; i++)
                    raw[rn + i] = (uint8_t)(src[i] - (i >= 3 ? src[i - 3] : 0));
                rn += row_b;
            } else {
                int f = (pred == 12) ? 2 : (y % 5);
                raw[rn++] = (uint8_t)f;
                for (size_t i = 0; i < row_b; i++) {
                    uint8_t a = i >= 3 ? src[i - 3] : 0;
                    uint8_t b = prev[i];
                    uint8_t c = i >= 3 ? prev[i - 3] : 0;
                    uint8_t pr = 0;
                    if (f == 1) pr = a;
                    else if (f == 2) pr = b;
                    else if (f == 3) pr = (uint8_t)(((unsigned)a + b) >> 1);
                    else if (f == 4) pr = paeth_ref(a, b, c);
                    raw[rn + i] = (uint8_t)(src[i] - pr);
                }
                rn += row_b;
                memcpy(prev, src, row_b);
            }
        }
        size_t nc = comprimir_almacenado(raw, rn, comp, (row_b + 1u) * (size_t)h + 1024u);
        COMPROBAR(nc > 0, "rgb8_pred %d compress", pred);
        memset(got, 0xAA, (size_t)dw * (size_t)dh * 3u);
        COMPROBAR(inflar_paralelo_rgb8_pred_reducir(comp, nc, 1, 4, w, h, pred, dw, dh, got) == 0 &&
                      memcmp(got, ref, (size_t)dw * (size_t)dh * 3u) == 0,
                  "rgb8_pred %d mismatch", pred);
    }

    // Filtro PNG inválido (5) debe fallar limpiamente.
    memset(raw, 0, (row_b + 1u) * (size_t)h);
    raw[0] = 5;
    {
        size_t nc = comprimir_almacenado(raw, (row_b + 1u) * (size_t)h, comp,
                                         (row_b + 1u) * (size_t)h + 1024u);
        COMPROBAR(inflar_paralelo_rgb8_pred_reducir(comp, nc, 1, 2, w, h, 15, dw, dh, got) == -1,
                  "rgb8_pred invalid filter accepted");
    }

fin:
    free(prev);
    free(comp);
    free(raw);
    free(got);
    free(ref);
    free(img);
}

int main(void) {
    prueba_vectores();
    prueba_errores();
    prueba_copias();
    prueba_grande();
    prueba_almacenado_grande();
    prueba_almacenado_entre_bloques();
    prueba_periodos();
    prueba_rgb8_pred();
    if (fallos) {
        printf("%d fallos\n", fallos);
        return 1;
    }
    printf("todo bien\n");
    return 0;
}
