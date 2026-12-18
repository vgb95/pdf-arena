// Prueba de estrés del inflador de Anacleto.
//
// Se compila y ejecuta con:
//   cc -std=c11 -Wall -Wextra -O2 -I src pruebas/test_inflar_estres.c src/inflar.c -pthread -o prueba_inflar_estres
//   ./prueba_inflar_estres
//
// Genera varios MB de datos pseudoaleatorios con semilla fija y los comprime
// con dos deflate mínimos propios: uno de bloques almacenados y fijos, y otro
// con muchos bloques dinámicos y copias LZ77. Comprueba inflar() e
// inflar_paralelo() (1, 2, 4 y 8 hilos) contra los datos originales, los casos
// límite (destino exacto y justo corto, truncado, adler malo, datos corruptos)
// y repite 100 veces la decodificación paralela para detectar no determinismo.
// Mide cada variante y avisa (sin fallar) si la paralela es más lenta.
//
// Sin frameworks: main() y la macro COMPROBAR.

#include "inflar.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

// Segundos de reloj de pared (el reloj de CPU no vale con hilos).
static double ahora(void) {
    struct timespec ts;
    (void)timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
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

// xorshift32: secuencia fija y reproducible.
static uint32_t azar(uint32_t *x) {
    uint32_t v = *x;
    v ^= v << 13;
    v ^= v >> 17;
    v ^= v << 5;
    *x = v;
    return v;
}

// Datos incompresibles: cualquier compresor mínimo los deja casi como están.
static void datos_aleatorios(uint8_t *p, size_t n) {
    uint32_t x = 0x9e3779b9u;
    size_t i;
    for (i = 0; i < n; i++) p[i] = (uint8_t)(azar(&x) >> 11);
}

// Datos con repeticiones locales y lejanas: el LZ77 produce copias que cruzan
// los tramos del camino paralelo.
static void datos_con_repeticiones(uint8_t *p, size_t n) {
    uint32_t x = 2463534242u;
    size_t i;
    for (i = 0; i < n; i++) {
        uint32_t v = azar(&x);
        if (i >= 4096 && (v & 7u) < 3u) p[i] = p[i - 1 - (v % 2048)];
        else if (i >= 33000 && (v & 31u) == 0) p[i] = p[i - 32768 + (v % 64)];
        else p[i] = (uint8_t)(v >> 13);
    }
}

// ------------------------------------------------------------ escritor de bits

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

// Vuelca los bits pendientes y alinea al byte (para los bloques almacenados).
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

// Bloque almacenado (BTYPE=00) de hasta 65535 bytes.
static void esc_bloque_almacenado(Escritor *e, const uint8_t *p, size_t m, int final) {
    size_t i;
    esc_bits(e, (uint32_t)final, 1);
    esc_bits(e, 0, 2);
    esc_cerrar(e);  // LEN/NLEN van alineados al byte
    esc_bits(e, (uint32_t)m, 16);
    esc_bits(e, (uint32_t)(~m) & 0xffffu, 16);
    for (i = 0; i < m; i++) esc_bits(e, p[i], 8);
}

// Bloque fijo (BTYPE=01) de literales, con su fin de bloque.
static void esc_bloque_fijo(Escritor *e, const uint8_t *p, size_t m, int final) {
    size_t i;
    esc_bits(e, (uint32_t)final, 1);
    esc_bits(e, 1, 2);
    for (i = 0; i < m; i++) esc_literal_fijo(e, p[i]);
    esc_literal_fijo(e, 256);
}

// Deflate mínimo propio: alterna bloques almacenados y fijos de literales y
// remata con un bloque final vacío.
static size_t comprimir_minimo(const uint8_t *src, size_t n, uint8_t *dst, size_t cap) {
    Escritor e = {dst, 0, cap, 0, 0, 0};
    size_t i = 0;
    int turno = 0;
    while (i < n && !e.desbordado) {
        size_t m;
        if (turno == 0) {
            m = n - i > 65535 ? 65535 : n - i;
            esc_bloque_almacenado(&e, src + i, m, 0);
        } else {
            m = n - i > 32768 ? 32768 : n - i;
            esc_bloque_fijo(&e, src + i, m, 0);
        }
        i += m;
        turno ^= 1;
    }
    if (!e.desbordado) {
        esc_bits(&e, 1, 1);
        esc_bits(&e, 1, 2);
        esc_literal_fijo(&e, 256);
        esc_cerrar(&e);
    }
    return e.desbordado ? 0 : e.n;
}

// ----------------------------------------------- compresor dinámico de prueba
// Adaptado de test_inflar.c: bloques dinámicos con una tabla fija (286
// símbolos de 9 bits y 30 distancias de 5 bits) y copias LZ77 por hash de 3
// bytes, con un bloque almacenado cada 32 KB.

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

// Cabecera de un bloque dinámico con tablas fijas. La tabla de longitudes usa
// solo dos símbolos, {5:1, 9:1}, y es completa.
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

// Comprime con muchos bloques dinámicos y copias LZ77: así hay muchas
// fronteras de bloque y copias que cruzan los tramos del camino paralelo.
static size_t comprimir_dinamico(const uint8_t *src, size_t n, uint8_t *dst, size_t cap) {
    Escritor e = {dst, 0, cap, 0, 0, 0};
    int32_t *cabeza = malloc(((size_t)1 << 16) * sizeof *cabeza);
    size_t i = 0, proximo_almacen = 0;
    size_t j;
    if (!cabeza) return 0;
    for (j = 0; j < ((size_t)1 << 16); j++) cabeza[j] = -1;
    while (i < n && !e.desbordado) {
        if (i >= proximo_almacen) {
            size_t m = n - i < 8192 ? n - i : 8192;
            esc_bloque_almacenado(&e, src + i, m, 0);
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

// ------------------------------------------------------------------ pruebas

// Decodifica 'comp' (nc bytes, crudo) de todas las maneras y compara con
// 'datos' (n bytes). Mide cada variante y avisa si la paralela es más lenta.
static void probar_stream(const char *nombre, const uint8_t *datos, size_t n,
                          const uint8_t *comp, size_t nc, int con_zlib) {
    uint8_t *sal = malloc(n);
    uint8_t *sal2 = malloc(n);
    double tseq;
    ptrdiff_t r1;
    int h;
    if (!sal || !sal2) {
        COMPROBAR(0, "%s: sin memoria", nombre);
        free(sal);
        free(sal2);
        return;
    }

    // Destino exacto: capacidad == longitud decodificada.
    tseq = ahora();
    r1 = inflar(comp, nc, sal, n, 1);
    tseq = ahora() - tseq;
    COMPROBAR(r1 == (ptrdiff_t)n && memcmp(sal, datos, n) == 0, "%s: secuencial (%td)", nombre, r1);
    printf("  %-10s secuencial         %8.1f ms\n", nombre, tseq * 1000.0);

    for (h = 1; h <= 8; h *= 2) {
        double tp;
        ptrdiff_t r;
        memset(sal2, 0, n);
        tp = ahora();
        r = inflar_paralelo(comp, nc, sal2, n, 1, h);
        tp = ahora() - tp;
        COMPROBAR(r == r1 && memcmp(sal, sal2, n) == 0, "%s: paralelo con %d hilos (%td)", nombre, h, r);
        printf("  %-10s paralelo %d hilos    %8.1f ms\n", nombre, h, tp * 1000.0);
        if (h > 1 && tp > tseq)
            printf("  AVISO %s: %d hilos (%.1f ms) tarda más que la secuencial (%.1f ms)\n",
                   nombre, h, tp * 1000.0, tseq * 1000.0);
    }

    // Destino justo corto: un byte menos de capacidad debe fallar.
    COMPROBAR(inflar(comp, nc, sal, n - 1, 1) == -1, "%s: destino corto", nombre);
    COMPROBAR(inflar_paralelo(comp, nc, sal, n - 1, 1, 4) == -1, "%s: destino corto paralelo", nombre);

    // Stream truncado.
    COMPROBAR(inflar(comp, nc / 2, sal, n, 1) == -1, "%s: truncado a la mitad", nombre);
    COMPROBAR(inflar_paralelo(comp, nc / 2, sal, n, 1, 4) == -1, "%s: truncado a la mitad paralelo", nombre);
    COMPROBAR(inflar(comp, nc - 1, sal, n, 1) == -1, "%s: truncado un byte", nombre);

    // Envoltorio zlib: adler correcto y adler malo.
    if (con_zlib) {
        uint8_t *env = malloc(nc + 6);
        if (!env) {
            COMPROBAR(0, "%s: sin memoria (zlib)", nombre);
        } else {
            uint32_t a = adler(datos, n);
            env[0] = 0x78;
            env[1] = 0x9c;
            memcpy(env + 2, comp, nc);
            env[2 + nc] = (uint8_t)(a >> 24);
            env[3 + nc] = (uint8_t)(a >> 16);
            env[4 + nc] = (uint8_t)(a >> 8);
            env[5 + nc] = (uint8_t)a;
            r1 = inflar(env, nc + 6, sal, n, 0);
            COMPROBAR(r1 == (ptrdiff_t)n && memcmp(sal, datos, n) == 0, "%s: zlib (%td)", nombre, r1);
            COMPROBAR(inflar_paralelo(env, nc + 6, sal2, n, 0, 4) == r1 && memcmp(sal, sal2, n) == 0,
                      "%s: zlib paralelo", nombre);
            env[5 + nc] ^= 1;
            COMPROBAR(inflar(env, nc + 6, sal, n, 0) == -1, "%s: adler malo", nombre);
            COMPROBAR(inflar_paralelo(env, nc + 6, sal, n, 0, 4) == -1, "%s: adler malo paralelo", nombre);
            free(env);
        }
    }
    free(sal);
    free(sal2);
}

// Corrompe bytes al azar (semilla fija) y comprueba que la decodificación
// termina y no se sale del destino. Con datos corruptos el resultado no está
// definido, así que si las variantes difieren se avisa en vez de fallar.
static void probar_corrupcion(const char *nombre, const uint8_t *comp, size_t nc, size_t n) {
    uint8_t *copia = malloc(nc);
    uint8_t *sal = malloc(n);
    uint8_t *sal2 = malloc(n);
    uint32_t x = 0x1234567u;
    int i;
    if (!copia || !sal || !sal2) {
        COMPROBAR(0, "%s: sin memoria (corrupción)", nombre);
        free(copia);
        free(sal);
        free(sal2);
        return;
    }
    for (i = 0; i < 8; i++) {
        ptrdiff_t r1, r2;
        size_t pos = (size_t)(azar(&x) % nc);
        memcpy(copia, comp, nc);
        copia[pos] ^= (uint8_t)(1u << (azar(&x) & 7u));
        r1 = inflar(copia, nc, sal, n, 1);
        r2 = inflar_paralelo(copia, nc, sal2, n, 1, 4);
        COMPROBAR(r1 < 0 || (size_t)r1 <= n, "%s: corrupto %d, secuencial fuera de capacidad (%td)", nombre, i, r1);
        COMPROBAR(r2 < 0 || (size_t)r2 <= n, "%s: corrupto %d, paralelo fuera de capacidad (%td)", nombre, i, r2);
        if (r1 >= 0 && r2 >= 0 && r1 == r2) {
            COMPROBAR(memcmp(sal, sal2, (size_t)r1) == 0,
                      "%s: corrupto %d, mismo tamaño (%td) y bytes distintos", nombre, i, r1);
        } else if (r1 != r2) {
            printf("  AVISO %s: corrupto %d, secuencial %td y paralelo %td\n", nombre, i, r1, r2);
        }
    }
    free(copia);
    free(sal);
    free(sal2);
}

// 100 decodificaciones paralelas del mismo stream: cualquier variación entre
// iteraciones sería no determinismo.
static void prueba_repeticiones(const char *nombre, const uint8_t *datos, size_t n,
                                const uint8_t *comp, size_t nc) {
    uint8_t *ref = malloc(n);
    uint8_t *sal = malloc(n);
    double t0;
    int i, hechas = 0;
    if (!ref || !sal) {
        COMPROBAR(0, "%s: sin memoria (repeticiones)", nombre);
        free(ref);
        free(sal);
        return;
    }
    COMPROBAR(inflar(comp, nc, ref, n, 1) == (ptrdiff_t)n && memcmp(ref, datos, n) == 0,
              "%s: referencia de las repeticiones", nombre);
    t0 = ahora();
    for (i = 0; i < 100; i++) {
        ptrdiff_t r;
        int ok;
        memset(sal, (uint8_t)i, n);  // envenenar: no vale leer restos
        r = inflar_paralelo(comp, nc, sal, n, 1, 4);
        ok = r == (ptrdiff_t)n && memcmp(sal, ref, n) == 0;
        COMPROBAR(ok, "%s: iteración %d (%td)", nombre, i, r);
        hechas++;
        if (!ok) break;
    }
    t0 = ahora() - t0;
    printf("  %-10s 100 repeticiones     %8.1f ms (%.2f ms cada una)\n",
           nombre, t0 * 1000.0, hechas ? t0 * 1000.0 / hechas : 0.0);
    free(ref);
    free(sal);
}

int main(void) {
    const size_t n1 = ((size_t)6) << 20;  // almacenados + fijos
    const size_t n2 = ((size_t)8) << 20;  // muchos bloques dinámicos
    const size_t n3 = ((size_t)6) << 20;  // repeticiones paralelas
    const size_t cap1 = n1 + n1 / 4 + 65536;
    const size_t cap2 = n2 + n2 / 4 + 65536;
    const size_t cap3 = n3 + n3 / 4 + 65536;
    uint8_t *d1 = malloc(n1), *d2 = malloc(n2), *d3 = malloc(n3);
    uint8_t *c1 = malloc(cap1), *c2 = malloc(cap2), *c3 = malloc(cap3);

    printf("Prueba de estrés del inflador: %zu + %zu + %zu bytes de datos\n", n1, n2, n3);

    if (!d1 || !d2 || !d3 || !c1 || !c2 || !c3) {
        COMPROBAR(0, "sin memoria");
    } else {
        size_t nc1, nc2, nc3;

        datos_aleatorios(d1, n1);
        nc1 = comprimir_minimo(d1, n1, c1, cap1);
        COMPROBAR(nc1 > 0, "compresor mínimo (%zu)", nc1);
        if (nc1) {
            printf("\nStream de bloques almacenados y fijos (%zu -> %zu bytes)\n", n1, nc1);
            probar_stream("almac+fijo", d1, n1, c1, nc1, 1);
            probar_corrupcion("almac+fijo", c1, nc1, n1);
        }

        datos_con_repeticiones(d2, n2);
        nc2 = comprimir_dinamico(d2, n2, c2, cap2);
        COMPROBAR(nc2 > 0, "compresor dinámico (%zu)", nc2);
        if (nc2) {
            printf("\nStream con muchos bloques dinámicos (%zu -> %zu bytes)\n", n2, nc2);
            probar_stream("dinámico", d2, n2, c2, nc2, 1);
            probar_corrupcion("dinámico", c2, nc2, n2);
        }

        datos_con_repeticiones(d3, n3);
        nc3 = comprimir_dinamico(d3, n3, c3, cap3);
        COMPROBAR(nc3 > 0, "compresor dinámico para repeticiones (%zu)", nc3);
        if (nc3) {
            printf("\nRepeticiones paralelas (%zu -> %zu bytes)\n", n3, nc3);
            if (nc3 < (((size_t)4) << 20))
                printf("  AVISO: el stream (%zu B) no llega a 4 MB; el camino paralelo delegará en el secuencial\n",
                       nc3);
            prueba_repeticiones("dinámico", d3, n3, c3, nc3);
        }
    }

    free(d1);
    free(d2);
    free(d3);
    free(c1);
    free(c2);
    free(c3);
    if (fallos) {
        printf("\n%d fallos\n", fallos);
        return 1;
    }
    printf("\ntodo bien\n");
    return 0;
}

// ---------------------------------------------------------------- cobertura
//
// Casos cubiertos:
//   - inflar() secuencial contra los datos originales, con destino exacto.
//   - inflar_paralelo() con 1, 2, 4 y 8 hilos sobre bloques almacenados,
//     fijos y muchos dinámicos con copias LZ77.
//   - destino justo corto, stream truncado (a la mitad y un byte), adler malo
//     y datos corruptos.
//   - 100 decodificaciones paralelas repetidas para detectar no determinismo.
//   - tiempos de cada variante, con aviso si la paralela es más lenta.
//
// Sin verificar aquí:
//   - FDICT (diccionario previo en zlib) y demás cabeceras inválidas: los
//     cubre test_inflar.c con vectores conocidos.
//   - Que el camino paralelo se haya usado de verdad: la API no lo dice; si el
//     stream no llega a 4 MB, inflar_paralelo delega en inflar (aquí se avisa
//     si pasara con las repeticiones).
//   - Comportamiento con memoria agotada a mitad de la decodificación.
//   - Un cuelgue real: si lo hubiera, la propia prueba se quedaría colgada.
