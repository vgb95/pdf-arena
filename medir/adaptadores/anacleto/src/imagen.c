// Módulo de imágenes de Anacleto.
//
// Ataca el gigapixel: 46.341 x 46.341 px (2.147.488.281 píxeles, más de 2^31,
// 6 GB en RGB de 8 bits) con Flate de nivel 1. Se descomprime por filas, se
// convierte cada fila y se suma en las cajas de la imagen reducida mientras se
// lee: en memoria solo hay una fila de origen, una fila de acumuladores y la
// salida reducida. Los contadores son de 64 bits porque 46341² desborda 32.
//
// El inflado es incremental (RFC 1950/1951) para poder consumir por filas un
// flujo de 6 GB; los filtros ASCIIHex, ASCII85, RunLength y LZW también se
// resuelven por tramos con estado propio.

#include "color.h"
#include "imagen.h"
#include "hilos.h"
#include "jpeg.h"

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define IMAGEN_NEON 1
#else
#define IMAGEN_NEON 0
#endif

// Interruptor de la ruta NEON, solo para las pruebas.
#if IMAGEN_NEON
static int neon_activo = 1;
#define NEON_ACTIVO() (neon_activo != 0)
#else
#define NEON_ACTIVO() 0
#endif

#ifdef ANACLETO_PRUEBAS
void imagen_ruta_neon(int activo) {
#if IMAGEN_NEON
    neon_activo = activo ? 1 : 0;
#else
    (void)activo;
#endif
}
#endif

// ================================================================
// Flujos de bytes con filtros encadenados
// ================================================================

typedef struct Flujo Flujo;

typedef enum { FL_CRUDO, FL_AHX, FL_A85, FL_RL, FL_LZW, FL_FLATE } TipoFlujo;

// Lector de bits sobre un flujo. En modo LSB (deflate) los bits llegan del
// menos significativo al más; en modo MSB (LZW) al revés.
typedef struct {
    Flujo *base;
    uint64_t bits;  // pendientes; en modo MSB alineados a la derecha
    int nbits;
    int msb;
    uint8_t buf[8192];
    size_t pos, fin;
    int error;
} LectorBits;

// Bits de la tabla rápida de Huffman: con 10 se resuelven de una vez los
// códigos cortos, que son casi todos los de un bloque dinámico típico.
#define HUFF_RAPIDO 10
#define HUFF_TABLA (1 << HUFF_RAPIDO)

// Árbol de Huffman de deflate: tabla rápida de HUFF_RAPIDO bits más
// decodificación canónica lenta para los códigos largos.
typedef struct {
    uint16_t cuenta[16];
    uint16_t simbolo[288];
    uint16_t primera[16];
    uint16_t base[16];
    int16_t rapido[HUFF_TABLA];
    uint8_t largo_rapido[HUFF_TABLA];
} Huffman;

// Inflado incremental (RFC 1951, con envoltorio zlib de RFC 1950 opcional).
typedef struct {
    LectorBits lb;
    int fase;  // 0 cabecera, 1 bloque, 2 almacenado, 3 Huffman, 5 adler, 6 fin
    int zlib;
    int ultimo;
    Huffman lit, dist;
    size_t almacenado;
    int copia;  // longitud de la copia pendiente
    int distancia;
    uint32_t adler_a, adler_b, adler_n;
    uint8_t historia[32768];
    uint64_t hist;
} Inflador;

typedef struct {
    LectorBits lb;
    uint16_t prefijo[4096];
    uint8_t sufijo[4096];
    uint16_t largo[4096];
    uint8_t pila[4096];
    int largo_pila, pos_pila;
    int siguiente, bits, previo;
    int temprano;
    int fin;
} EstadoLZW;

typedef struct {
    uint64_t grupo;
    int n;
    uint8_t salida[4];
    int pos_salida, n_salida;
    int fin;
} EstadoA85;

typedef struct {
    int modo;  // 0 longitud, 1 literal, 2 repetición
    int cuenta;
    uint8_t valor;
    int fin;
} EstadoRL;

typedef struct {
    int alto;  // nibble pendiente, o -1
    int fin;
} EstadoAHX;

struct Flujo {
    TipoFlujo tipo;
    Flujo *base;
    const uint8_t *datos;
    size_t n, pos;
    union {
        EstadoAHX ahx;
        EstadoA85 a85;
        EstadoRL rl;
        EstadoLZW lzw;
        Inflador flate;
    } u;
};

static size_t flujo_leer(Flujo *f, uint8_t *dst, size_t max);

static int flujo_byte(Flujo *f) {
    uint8_t b;
    return flujo_leer(f, &b, 1) ? (int)b : -1;
}

// ------------------------------------------------------------------ lector de bits

static void lb_iniciar(LectorBits *lb, Flujo *base, int msb) {
    memset(lb, 0, sizeof *lb);
    lb->base = base;
    lb->msb = msb;
}

// La carga de 8 bytes de golpe interpreta la memoria como un entero
// little-endian; en big-endian queda el camino byte a byte.
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define LB_BULTO 0
#else
#define LB_BULTO 1
#endif

static void lb_rellenar(LectorBits *lb) {
    while (lb->nbits <= 48) {
        if (lb->pos == lb->fin) {
            size_t k = flujo_leer(lb->base, lb->buf, sizeof lb->buf);
            if (k == 0) return;
            lb->pos = 0;
            lb->fin = k;
        }
        // Con 8 bytes o más en el búfer, vuelca de golpe los que caben en el
        // acumulador de 64 bits; la cola sigue por el camino lento. Solo en
        // modo LSB (deflate), que es el que apila hacia arriba.
        if (LB_BULTO && !lb->msb && lb->fin - lb->pos >= 8) {
            int k = (64 - lb->nbits) >> 3;  // 1..8 bytes
            uint64_t v;
            memcpy(&v, lb->buf + lb->pos, 8);
            if (k < 8) v &= ((uint64_t)1 << (8 * k)) - 1;
            lb->bits |= v << lb->nbits;
            lb->nbits += 8 * k;
            lb->pos += (size_t)k;
            continue;
        }
        uint8_t b = lb->buf[lb->pos++];
        if (lb->msb) lb->bits = (lb->bits << 8) | b;
        else lb->bits |= (uint64_t)b << lb->nbits;
        lb->nbits += 8;
    }
}

// Devuelve n bits sin consumirlos; si no hay suficientes, rellena con ceros.
static uint32_t lb_mirar(LectorBits *lb, int n) {
    if (lb->nbits < n) lb_rellenar(lb);
    uint64_t mascara = ((uint64_t)1 << n) - 1;
    if (lb->msb) {
        if (lb->nbits < n) {
            uint64_t m = ((uint64_t)1 << lb->nbits) - 1;
            return (uint32_t)((lb->bits & m) << (n - lb->nbits));
        }
        return (uint32_t)((lb->bits >> (lb->nbits - n)) & mascara);
    }
    return (uint32_t)(lb->bits & mascara);
}

static void lb_saltar(LectorBits *lb, int n) {
    if (n <= 0) return;
    if (lb->nbits < n) {
        lb->error = 1;
        lb->nbits = 0;
        lb->bits = 0;
        return;
    }
    lb->nbits -= n;
    if (lb->msb) lb->bits &= ((uint64_t)1 << lb->nbits) - 1;
    else lb->bits >>= n;
}

static uint32_t lb_leer(LectorBits *lb, int n) {
    if (n == 0) return 0;
    if (lb->nbits < n) lb_rellenar(lb);
    if (lb->nbits < n) {
        lb->error = 1;
        return 0;
    }
    uint32_t v = lb_mirar(lb, n);
    lb_saltar(lb, n);
    return v;
}

// ------------------------------------------------------------------ Huffman

static void huff_construir(Huffman *h, const uint8_t *longitudes, int nsimb) {
    memset(h->cuenta, 0, sizeof h->cuenta);
    for (int i = 0; i < nsimb; i++) h->cuenta[longitudes[i]]++;
    h->cuenta[0] = 0;

    uint16_t offset[16];
    offset[0] = 0;
    offset[1] = 0;
    for (int l = 1; l < 15; l++) offset[l + 1] = (uint16_t)(offset[l] + h->cuenta[l]);
    for (int i = 0; i < nsimb; i++)
        if (longitudes[i]) h->simbolo[offset[longitudes[i]]++] = (uint16_t)i;

    for (int i = 0; i < HUFF_TABLA; i++) {
        h->rapido[i] = -1;
        h->largo_rapido[i] = 0;
    }

    int codigo = 0;
    int indice = 0;
    for (int l = 1; l <= 15; l++) {
        h->primera[l] = (uint16_t)codigo;
        h->base[l] = (uint16_t)indice;
        for (int k = 0; k < h->cuenta[l]; k++) {
            int sim = h->simbolo[indice++];
            if (l <= HUFF_RAPIDO) {
                // Los códigos van MSB primero y el lector devuelve LSB primero.
                int rev = 0, c = codigo, m = l;
                while (m--) {
                    rev = (rev << 1) | (c & 1);
                    c >>= 1;
                }
                for (int j = rev; j < HUFF_TABLA; j += 1 << l) {
                    h->rapido[j] = (int16_t)sim;
                    h->largo_rapido[j] = (uint8_t)l;
                }
            }
            codigo++;
        }
        codigo <<= 1;
    }
}

static int huff_decodificar(Inflador *z, const Huffman *h) {
    uint32_t v = lb_mirar(&z->lb, HUFF_RAPIDO);
    int16_t sim = h->rapido[v];
    if (sim >= 0 && h->largo_rapido[v] <= z->lb.nbits) {
        lb_saltar(&z->lb, h->largo_rapido[v]);
        return sim;
    }
    // Camino lento: códigos de más de HUFF_RAPIDO bits, bit a bit.
    int codigo = 0;
    for (int l = 1; l <= 15; l++) {
        uint32_t b = lb_leer(&z->lb, 1);
        if (z->lb.error) return -1;
        codigo = (codigo << 1) | (int)b;
        int dif = codigo - (int)h->primera[l];
        if (dif >= 0 && dif < (int)h->cuenta[l]) return h->simbolo[h->base[l] + dif];
    }
    z->lb.error = 1;
    return -1;
}

static const uint16_t largos_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t largos_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static void huff_fijo(Huffman *lit, Huffman *dist) {
    uint8_t l[288];
    int i = 0;
    for (; i < 144; i++) l[i] = 8;
    for (; i < 256; i++) l[i] = 9;
    for (; i < 280; i++) l[i] = 7;
    for (; i < 288; i++) l[i] = 8;
    huff_construir(lit, l, 288);
    uint8_t d[30];
    for (i = 0; i < 30; i++) d[i] = 5;
    huff_construir(dist, d, 30);
}

static int flate_dinamico(Inflador *z) {
    int hlit = (int)lb_leer(&z->lb, 5) + 257;
    int hdist = (int)lb_leer(&z->lb, 5) + 1;
    int hclen = (int)lb_leer(&z->lb, 4) + 4;
    if (z->lb.error || hlit > 286 || hdist > 30) return 0;
    static const uint8_t orden[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5,
                                     11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint8_t lc[19];
    memset(lc, 0, sizeof lc);
    for (int i = 0; i < hclen; i++) lc[orden[i]] = (uint8_t)lb_leer(&z->lb, 3);
    Huffman hc;
    huff_construir(&hc, lc, 19);

    uint8_t lleno[286 + 30];
    int n = hlit + hdist;
    int i = 0;
    while (i < n) {
        int s = huff_decodificar(z, &hc);
        if (s < 0) return 0;
        if (s < 16) {
            lleno[i++] = (uint8_t)s;
        } else {
            int rep;
            int v = 0;
            if (s == 16) {
                if (i == 0) return 0;
                v = lleno[i - 1];
                rep = 3 + (int)lb_leer(&z->lb, 2);
            } else if (s == 17) {
                rep = 3 + (int)lb_leer(&z->lb, 3);
            } else if (s == 18) {
                rep = 11 + (int)lb_leer(&z->lb, 7);
            } else {
                return 0;
            }
            if (i + rep > n) return 0;
            while (rep--) lleno[i++] = (uint8_t)v;
        }
    }
    huff_construir(&z->lit, lleno, hlit);
    huff_construir(&z->dist, lleno + hlit, hdist);
    return 1;
}

// Actualiza historia y adler32 con un byte emitido.
static void z_emitir(Inflador *z, uint8_t b) {
    z->historia[(size_t)(z->hist & 32767)] = b;
    z->hist++;
    z->adler_a += b;
    z->adler_b += z->adler_a;
    if (++z->adler_n == 5552) {
        z->adler_a %= 65521;
        z->adler_b %= 65521;
        z->adler_n = 0;
    }
}

static void flate_iniciar(Flujo *f) {
    Inflador *z = &f->u.flate;
    lb_iniciar(&z->lb, f->base, 0);
    z->fase = 0;
    z->adler_a = 1;
}

static size_t flate_leer(Flujo *f, uint8_t *dst, size_t max) {
    Inflador *z = &f->u.flate;
    size_t out = 0;
    while (out < max && z->fase != 6 && !z->lb.error) {
        if (z->copia > 0) {
            uint8_t b = z->historia[(size_t)((z->hist - (uint64_t)z->distancia) & 32767)];
            dst[out++] = b;
            z_emitir(z, b);
            z->copia--;
            continue;
        }
        switch (z->fase) {
        case 0: {  // cabecera zlib, o deflate crudo
            uint32_t cab = lb_mirar(&z->lb, 16);
            if (z->lb.nbits < 16) {
                z->lb.error = 1;
                break;
            }
            uint32_t b0 = cab & 0xff, b1 = (cab >> 8) & 0xff;
            if ((b0 & 0x0f) == 8 && ((b0 << 8) | b1) % 31 == 0) {
                z->zlib = 1;
                lb_saltar(&z->lb, 16);
                if (b1 & 0x20) lb_saltar(&z->lb, 32);  // diccionario predefinido
            } else {
                z->zlib = 0;
            }
            z->fase = 1;
            break;
        }
        case 1: {  // cabecera de bloque
            z->ultimo = (int)lb_leer(&z->lb, 1);
            int tipo = (int)lb_leer(&z->lb, 2);
            if (z->lb.error) break;
            if (tipo == 0) {
                lb_saltar(&z->lb, z->lb.nbits % 8);
                uint32_t largo = lb_leer(&z->lb, 16);
                uint32_t nlarga = lb_leer(&z->lb, 16);
                if (z->lb.error || ((largo ^ 0xffffu) != nlarga)) {
                    z->lb.error = 1;
                    break;
                }
                z->almacenado = largo;
                z->fase = 2;
            } else if (tipo == 1) {
                huff_fijo(&z->lit, &z->dist);
                z->fase = 3;
            } else if (tipo == 2) {
                if (!flate_dinamico(z)) {
                    z->lb.error = 1;
                    break;
                }
                z->fase = 3;
            } else {
                z->lb.error = 1;
            }
            break;
        }
        case 2: {  // bloque almacenado
            if (z->almacenado == 0) {
                z->fase = z->ultimo ? 5 : 1;
                break;
            }
            uint8_t b = (uint8_t)lb_leer(&z->lb, 8);
            if (z->lb.error) break;
            dst[out++] = b;
            z_emitir(z, b);
            z->almacenado--;
            break;
        }
        case 3: {  // símbolos Huffman
            int sim = huff_decodificar(z, &z->lit);
            if (sim < 0) {
                z->lb.error = 1;
                break;
            }
            if (sim < 256) {
                dst[out++] = (uint8_t)sim;
                z_emitir(z, (uint8_t)sim);
            } else if (sim == 256) {
                z->fase = z->ultimo ? 5 : 1;
            } else if (sim <= 285) {
                int i = sim - 257;
                int largo = largos_base[i] + (int)lb_leer(&z->lb, largos_extra[i]);
                int ds = huff_decodificar(z, &z->dist);
                if (ds < 0 || ds > 29) {
                    z->lb.error = 1;
                    break;
                }
                int distancia = dist_base[ds] + (int)lb_leer(&z->lb, dist_extra[ds]);
                if (z->lb.error || z->hist < (uint64_t)distancia) {
                    z->lb.error = 1;
                    break;
                }
                z->copia = largo;
                z->distancia = distancia;
            } else {
                z->lb.error = 1;
            }
            break;
        }
        case 5: {  // adler32 final
            if (!z->zlib) {  // deflate crudo: no lleva comprobación
                z->fase = 6;
                break;
            }
            lb_saltar(&z->lb, z->lb.nbits % 8);
            uint32_t v = lb_leer(&z->lb, 32);
            if (z->lb.error) break;
            uint32_t esperado = ((v & 0xffu) << 24) | ((v & 0xff00u) << 8) |
                                ((v >> 8) & 0xff00u) | (v >> 24);
            z->adler_a %= 65521;
            z->adler_b %= 65521;
            if (esperado != ((z->adler_b << 16) | z->adler_a)) {
                z->lb.error = 1;
                break;
            }
            z->fase = 6;
            break;
        }
        default:
            z->fase = 6;
            break;
        }
    }
    return out;
}

// ------------------------------------------------------------------ ASCIIHex

static int hex_valor(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t ahx_leer(Flujo *f, uint8_t *dst, size_t max) {
    EstadoAHX *s = &f->u.ahx;
    size_t out = 0;
    while (out < max && !s->fin) {
        int c = flujo_byte(f->base);
        if (c < 0) {
            if (s->alto >= 0) dst[out++] = (uint8_t)(s->alto << 4);
            s->alto = -1;
            s->fin = 1;
            break;
        }
        if (c == '>') {
            if (s->alto >= 0) dst[out++] = (uint8_t)(s->alto << 4);
            s->alto = -1;
            s->fin = 1;
            break;
        }
        int v = hex_valor(c);
        if (v < 0) continue;
        if (s->alto < 0) {
            s->alto = v;
        } else {
            dst[out++] = (uint8_t)((s->alto << 4) | v);
            s->alto = -1;
        }
    }
    return out;
}

// ------------------------------------------------------------------ ASCII85

static void a85_cerrar(EstadoA85 *s) {
    int n = s->n;
    if (n > 1) {
        uint64_t grupo = s->grupo;
        while (n < 5) {
            grupo = grupo * 85 + 84;
            n++;
        }
        uint32_t v = (uint32_t)grupo;
        s->salida[0] = (uint8_t)(v >> 24);
        s->salida[1] = (uint8_t)(v >> 16);
        s->salida[2] = (uint8_t)(v >> 8);
        s->salida[3] = (uint8_t)v;
        s->n_salida = s->n - 1;
        s->pos_salida = 0;
    }
    s->n = 0;
    s->grupo = 0;
    s->fin = 1;
}

static size_t a85_leer(Flujo *f, uint8_t *dst, size_t max) {
    EstadoA85 *s = &f->u.a85;
    size_t out = 0;
    while (out < max) {
        if (s->pos_salida < s->n_salida) {
            dst[out++] = s->salida[s->pos_salida++];
            continue;
        }
        if (s->fin) break;
        int c = flujo_byte(f->base);
        if (c < 0) {
            a85_cerrar(s);
            continue;
        }
        if (c == '~') {
            int c2;
            do {
                c2 = flujo_byte(f->base);
            } while (c2 >= 0 && c2 != '>');
            a85_cerrar(s);
            continue;
        }
        if (c == 'z' && s->n == 0) {
            s->salida[0] = s->salida[1] = s->salida[2] = s->salida[3] = 0;
            s->n_salida = 4;
            s->pos_salida = 0;
            continue;
        }
        if (c < '!' || c > 'u') continue;  // espacios y ruido entre grupos
        s->grupo = s->grupo * 85 + (uint64_t)(c - '!');
        if (++s->n == 5) {
            uint32_t v = (uint32_t)s->grupo;
            s->salida[0] = (uint8_t)(v >> 24);
            s->salida[1] = (uint8_t)(v >> 16);
            s->salida[2] = (uint8_t)(v >> 8);
            s->salida[3] = (uint8_t)v;
            s->n_salida = 4;
            s->pos_salida = 0;
            s->n = 0;
            s->grupo = 0;
        }
    }
    return out;
}

// ------------------------------------------------------------------ RunLength

static size_t rl_leer(Flujo *f, uint8_t *dst, size_t max) {
    EstadoRL *s = &f->u.rl;
    size_t out = 0;
    while (out < max) {
        if (s->cuenta > 0) {
            if (s->modo == 1) {
                int c = flujo_byte(f->base);
                if (c < 0) {
                    s->fin = 1;
                    break;
                }
                dst[out++] = (uint8_t)c;
            } else {
                dst[out++] = s->valor;
            }
            if (--s->cuenta == 0) s->modo = 0;
            continue;
        }
        if (s->fin) break;
        int c = flujo_byte(f->base);
        if (c < 0) {
            s->fin = 1;
            break;
        }
        if (c == 128) {
            s->fin = 1;
            break;
        }
        if (c < 128) {
            s->modo = 1;
            s->cuenta = c + 1;
        } else {
            int v = 0;
            s->modo = 2;
            s->cuenta = 257 - c;
            v = flujo_byte(f->base);
            if (v < 0) {
                s->fin = 1;
                break;
            }
            s->valor = (uint8_t)v;
        }
    }
    return out;
}

// ------------------------------------------------------------------ LZW

static void lzw_iniciar(Flujo *f) {
    EstadoLZW *s = &f->u.lzw;
    lb_iniciar(&s->lb, f->base, 1);
    s->bits = 9;
    s->siguiente = 258;
    s->previo = -1;
    s->temprano = 1;
    for (int i = 0; i < 256; i++) {
        s->sufijo[i] = (uint8_t)i;
        s->largo[i] = 1;
        s->prefijo[i] = 0;
    }
}

// Expande la cadena de 'codigo' en pila y devuelve su primer byte.
static int lzw_expandir(EstadoLZW *s, int codigo) {
    int c = codigo;
    int i = s->largo[c];
    while (c >= 258) {
        if (i <= 0) {  // cadena corrupta: no puede cerrarse
            s->largo_pila = 0;
            s->pos_pila = 0;
            s->fin = 1;
            return 0;
        }
        s->pila[--i] = s->sufijo[c];
        c = s->prefijo[c];
    }
    if (i <= 0) {
        s->largo_pila = 0;
        s->pos_pila = 0;
        s->fin = 1;
        return 0;
    }
    s->pila[--i] = (uint8_t)c;
    s->pos_pila = 0;
    s->largo_pila = s->largo[codigo];
    return s->pila[0];
}

static size_t lzw_leer(Flujo *f, uint8_t *dst, size_t max) {
    EstadoLZW *s = &f->u.lzw;
    size_t out = 0;
    while (out < max) {
        if (s->pos_pila < s->largo_pila) {
            dst[out++] = s->pila[s->pos_pila++];
            continue;
        }
        if (s->fin) break;
        int codigo = (int)lb_leer(&s->lb, s->bits);
        if (s->lb.error) {
            s->fin = 1;
            break;
        }
        if (codigo == 256) {
            s->bits = 9;
            s->siguiente = 258;
            s->previo = -1;
            continue;
        }
        if (codigo == 257) {
            s->fin = 1;
            break;
        }
        if (s->previo < 0) {
            if (codigo > 255) {
                s->fin = 1;
                break;
            }
            s->pila[0] = (uint8_t)codigo;
            s->largo_pila = 1;
            s->pos_pila = 0;
            s->previo = codigo;
            continue;
        }
        int primero = 0;
        if (codigo < s->siguiente) {
            primero = lzw_expandir(s, codigo);
        } else if (codigo == s->siguiente) {
            primero = lzw_expandir(s, s->previo);
            s->pila[s->largo_pila++] = (uint8_t)primero;
        } else {
            s->fin = 1;
            break;
        }
        if (s->siguiente < 4096) {
            s->prefijo[s->siguiente] = (uint16_t)s->previo;
            s->sufijo[s->siguiente] = (uint8_t)primero;
            s->largo[s->siguiente] = (uint16_t)(s->largo[s->previo] + 1);
            s->siguiente++;
            if (s->bits < 12 && s->siguiente >= (1 << s->bits) - s->temprano) s->bits++;
        }
        s->previo = codigo;
    }
    return out;
}

// ------------------------------------------------------------------ despachador

static size_t flujo_leer(Flujo *f, uint8_t *dst, size_t max) {
    switch (f->tipo) {
    case FL_CRUDO: {
        size_t k = f->n - f->pos;
        if (k > max) k = max;
        if (k) {
            memcpy(dst, f->datos + f->pos, k);
            f->pos += k;
        }
        return k;
    }
    case FL_AHX:
        return ahx_leer(f, dst, max);
    case FL_A85:
        return a85_leer(f, dst, max);
    case FL_RL:
        return rl_leer(f, dst, max);
    case FL_LZW:
        return lzw_leer(f, dst, max);
    case FL_FLATE:
        return flate_leer(f, dst, max);
    }
    return 0;
}

// Componentes por píxel del flujo de muestras (una máscara esténcil es de 1 bit).
static int componentes_flujo(const FuenteImagen *f) {
    return f->mascara ? 1 : f->componentes;
}

// ================================================================
// Filas de la imagen
// ================================================================

typedef struct {
    Flujo *flujo;
    int64_t fila_bytes;
    int predictor;
    int bpp;      // bytes por píxel para PNG
    int colores;  // componentes para TIFF
    int bpc;      // bits por componente para TIFF
    uint8_t *buf;      // fila leída; con PNG lleva el byte de filtro delante
    uint8_t *fila;     // fila con el predictor ya aplicado
    uint8_t *anterior;  // fila previa, para PNG
} LectorFilas;

static void lf_liberar(LectorFilas *lf) {
    free(lf->buf);
    free(lf->fila);
    free(lf->anterior);
    lf->buf = NULL;
    lf->fila = NULL;
    lf->anterior = NULL;
}

static AEstado lf_iniciar(LectorFilas *lf, Flujo *flujo, const FuenteImagen *f, int64_t fila_bytes) {
    memset(lf, 0, sizeof *lf);
    lf->flujo = flujo;
    lf->fila_bytes = fila_bytes;
    lf->predictor = f->predictor;
    lf->colores = f->colores > 0 ? f->colores : componentes_flujo(f);
    lf->bpc = f->bpc_predictor > 0 ? f->bpc_predictor : f->bpc;
    lf->bpp = (lf->colores * lf->bpc + 7) / 8;
    if (lf->bpp < 1) lf->bpp = 1;
    size_t n = (size_t)fila_bytes;
    lf->buf = a_malloc(n + 1);
    lf->fila = a_malloc(n);
    lf->anterior = a_calloc(n, 1);
    if (!lf->buf || !lf->fila || !lf->anterior) {
        lf_liberar(lf);
        return A_ERR_MEMORIA;
    }
    return A_OK;
}

static int paeth(int a, int b, int c) {
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

static void predictor_png(uint8_t *fila, const uint8_t *anterior, int64_t n, int bpp, int tipo) {
    for (int64_t i = 0; i < n; i++) {
        int a = i >= bpp ? fila[i - bpp] : 0;
        int b = anterior[i];
        int c = i >= bpp ? anterior[i - bpp] : 0;
        switch (tipo) {
        case 1:
            fila[i] = (uint8_t)(fila[i] + a);
            break;
        case 2:
            fila[i] = (uint8_t)(fila[i] + b);
            break;
        case 3:
            fila[i] = (uint8_t)(fila[i] + ((a + b) >> 1));
            break;
        case 4:
            fila[i] = (uint8_t)(fila[i] + paeth(a, b, c));
            break;
        default:
            break;
        }
    }
}

// Predictor TIFF (2): diferencia horizontal por muestra, módulo 2^bpc.
static unsigned muestra_bits(const uint8_t *fila, int64_t indice, int bpc) {
    switch (bpc) {
    case 16:
        return ((unsigned)fila[indice * 2] << 8) | (unsigned)fila[indice * 2 + 1];
    case 8:
        return fila[indice];
    case 4:
        return (unsigned)(fila[indice >> 1] >> (4 * (1 - (int)(indice & 1)))) & 0xfu;
    case 2:
        return (unsigned)(fila[indice >> 2] >> (2 * (3 - (int)(indice & 3)))) & 0x3u;
    case 1:
        return (unsigned)(fila[indice >> 3] >> (7 - (int)(indice & 7))) & 0x1u;
    }
    return 0;
}

static void pon_bits(uint8_t *fila, int64_t indice, int bpc, unsigned v) {
    switch (bpc) {
    case 16:
        fila[indice * 2] = (uint8_t)((v >> 8) & 0xffu);
        fila[indice * 2 + 1] = (uint8_t)(v & 0xffu);
        break;
    case 8:
        fila[indice] = (uint8_t)v;
        break;
    case 4: {
        int64_t i = indice >> 1;
        int s = 4 * (1 - (int)(indice & 1));
        fila[i] = (uint8_t)((fila[i] & ~(0xfu << s)) | ((v & 0xfu) << s));
        break;
    }
    case 2: {
        int64_t i = indice >> 2;
        int s = 2 * (3 - (int)(indice & 3));
        fila[i] = (uint8_t)((fila[i] & ~(0x3u << s)) | ((v & 0x3u) << s));
        break;
    }
    case 1: {
        int64_t i = indice >> 3;
        int s = 7 - (int)(indice & 7);
        fila[i] = (uint8_t)((fila[i] & ~(0x1u << s)) | ((v & 0x1u) << s));
        break;
    }
    }
}

static void predictor_tiff(uint8_t *fila, int64_t n, int colores, int bpc) {
    if (colores < 1) colores = 1;
    if (bpc == 8) {
        for (int64_t i = colores; i < n; i++) fila[i] = (uint8_t)(fila[i] + fila[i - colores]);
        return;
    }
    int64_t muestras = n * 8 / bpc;
    unsigned tope = (1u << bpc) - 1;
    for (int64_t i = colores; i < muestras; i++) {
        unsigned v = muestra_bits(fila, i, bpc) + muestra_bits(fila, i - colores, bpc);
        pon_bits(fila, i, bpc, v & tope);
    }
}

// 1 = fila leída, 0 = fin, -1 = formato.
static int lf_leer(LectorFilas *lf) {
    int64_t n = lf->fila_bytes;
    uint8_t *dst = lf->fila;
    if (lf->predictor >= 10) {
        dst = lf->buf;
        n = lf->fila_bytes + 1;
    }
    int64_t leido = 0;
    while (leido < n) {
        size_t k = flujo_leer(lf->flujo, dst + leido, (size_t)(n - leido));
        if (k == 0) break;
        leido += (int64_t)k;
    }
    if (leido == 0) return 0;
    if (leido < n) return -1;
    if (lf->predictor >= 10) {
        int tipo = lf->buf[0];
        memcpy(lf->fila, lf->buf + 1, (size_t)lf->fila_bytes);
        predictor_png(lf->fila, lf->anterior, lf->fila_bytes, lf->bpp, tipo);
        memcpy(lf->anterior, lf->fila, (size_t)lf->fila_bytes);
    } else if (lf->predictor == 2) {
        predictor_tiff(lf->fila, lf->fila_bytes, lf->colores, lf->bpc);
    }
    return 1;
}

// ================================================================
// Conversión de muestras a RGB
// ================================================================

static int componentes_espacio(ImEspacio e) {
    switch (e) {
    case IM_ESPACIO_GRAY:
        return 1;
    case IM_ESPACIO_RGB:
        return 3;
    case IM_ESPACIO_CMYK:
        return 4;
    }
    return 1;
}

static uint8_t canal(double v) {
    if (v <= 0.0) return 0;
    if (v >= 1.0) return 255;
    return (uint8_t)(v * 255.0 + 0.5);
}

static void a_rgb(ImEspacio esp, const double *c, uint8_t *rgb) {
    switch (esp) {
    case IM_ESPACIO_GRAY: {
        uint8_t v = canal(c[0]);
        rgb[0] = v;
        rgb[1] = v;
        rgb[2] = v;
        break;
    }
    case IM_ESPACIO_RGB:
        rgb[0] = canal(c[0]);
        rgb[1] = canal(c[1]);
        rgb[2] = canal(c[2]);
        break;
    case IM_ESPACIO_CMYK: {
        float crgb[3];
        color_cmyk_a_rgb((float)c[0], (float)c[1], (float)c[2], (float)c[3], crgb);
        rgb[0] = canal((double)crgb[0]);
        rgb[1] = canal((double)crgb[1]);
        rgb[2] = canal((double)crgb[2]);
        break;
    }
    }
}

// Aplica /Decode a una muestra de 'bpc' bits; devuelve un valor normalizado.
static double decodificar(const FuenteImagen *f, int c, unsigned v, int bpc) {
    double maximo = (double)((1u << bpc) - 1u);
    double t = (double)v / maximo;
    if (f->decodifica) {
        double dmin = f->decodifica[2 * c];
        double dmax = f->decodifica[2 * c + 1];
        return dmin + t * (dmax - dmin);
    }
    return t;
}

#define IM_MAX_COMP 32

// ¿El /Decode no cambia nada? Con [0 1] por componente la muestra vale igual
// y se conserva la copia directa.
static int decodifica_identidad(const FuenteImagen *f) {
    if (!f->decodifica) return 1;
    int n = f->componentes;
    if (n < 1) n = 1;
    if (n > IM_MAX_COMP) n = IM_MAX_COMP;
    for (int k = 0; k < n; k++)
        if (f->decodifica[2 * k] != 0.0 || f->decodifica[2 * k + 1] != 1.0) return 0;
    return 1;
}

// ¿La muestra cae en todos los rangos de la clave de color (/Mask array)? Se
// compara con el valor crudo de cada componente, antes de /Decode.
static int clave_apaga(const FuenteImagen *f, const unsigned *v, int n) {
    if (!f->clave_color) return 0;
    for (int k = 0; k < n; k++) {
        double lo = f->clave_color[2 * k];
        double hi = f->clave_color[2 * k + 1];
        if ((double)v[k] < lo || (double)v[k] > hi) return 0;
    }
    return 1;
}

// Deshace el pre-mezclado contra /Matte en el espacio nativo de la imagen
// antes de convertir a RGB (ISO 32000-1 §11.6.5.3).
static void unmatte_muestra(const FuenteImagen *f, double *c, int n,
                            const uint8_t *matte_alfa, int matte_w, int matte_h,
                            int64_t x, int64_t y, int64_t ancho, int64_t alto) {
    if (!matte_alfa || matte_w <= 0 || matte_h <= 0 || !f->smask || !f->smask->matte)
        return;
    if (f->smask->n_matte < n) return;
    int64_t my = (alto > 0) ? (y * (int64_t)matte_h / alto) : 0;
    int64_t mx = (ancho > 0) ? (x * (int64_t)matte_w / ancho) : 0;
    if (my < 0) my = 0;
    else if (my >= matte_h) my = matte_h - 1;
    if (mx < 0) mx = 0;
    else if (mx >= matte_w) mx = matte_w - 1;
    uint8_t au = matte_alfa[(size_t)my * (size_t)matte_w + (size_t)mx];
    if (au == 255u) return;
    double a = (double)au * (1.0 / 255.0);
    for (int k = 0; k < n; k++) {
        double m = (double)f->smask->matte[k];
        if (au == 0u) {
            c[k] = m;
            continue;
        }
        double u = m + (c[k] - m) / a;
        double lo = 0.0, hi = 1.0;
        if (f->decodifica && f->n_decodifica >= 2 * (k + 1)) {
            double d0 = f->decodifica[2 * k], d1 = f->decodifica[2 * k + 1];
            lo = d0 < d1 ? d0 : d1;
            hi = d0 > d1 ? d0 : d1;
        }
        if (u < lo) u = lo;
        else if (u > hi) u = hi;
        c[k] = u;
    }
}

// Convierte una fila de muestras empaquetadas a RGB y, si hace falta, alfa.
// paleta_rgb son las entradas de Indexed ya convertidas.
static void fila_a_rgb_m(const FuenteImagen *f, const uint8_t *fila, int64_t ancho,
                         uint8_t *rgb, uint8_t *alfa, int como_alfa,
                         const uint8_t (*paleta_rgb)[3],
                         const uint8_t *matte_alfa, int matte_w, int matte_h,
                         int64_t y, int64_t alto) {
    int con_matte = matte_alfa && f->smask && f->smask->matte &&
                    f->smask->n_matte >= (f->componentes > 0 ? f->componentes : 1);
    int dec_id = decodifica_identidad(f);
    // Rutas rápidas sin color_convertir_fn, clave_color ni matte: evitan a_rgb()
    // y muestra_bits() por píxel en los formatos más frecuentes.
    if (!f->color_convertir_fn && !f->clave_color && !con_matte) {
        if (como_alfa && !rgb && alfa && !f->mascara && !f->indexed) {
            if (f->bpc == 8 && f->componentes == 1 && f->espacio == IM_ESPACIO_GRAY && dec_id) {
                memcpy(alfa, fila, (size_t)ancho);
                return;
            }
            if (f->bpc == 1 && f->componentes == 1 && f->espacio == IM_ESPACIO_GRAY) {
                int inv = (f->decodifica && f->n_decodifica >= 2 &&
                           f->decodifica[0] == 1.0 && f->decodifica[1] == 0.0);
                if (dec_id || inv) {
                    uint8_t b0 = inv ? 255u : 0u;
                    uint8_t b1 = inv ? 0u : 255u;
                    int64_t bytes = ancho >> 3;
                    for (int64_t bi = 0; bi < bytes; bi++) {
                        uint8_t byte = fila[bi];
                        uint8_t *d = alfa + (bi << 3);
                        d[0] = (byte & 0x80u) ? b1 : b0;
                        d[1] = (byte & 0x40u) ? b1 : b0;
                        d[2] = (byte & 0x20u) ? b1 : b0;
                        d[3] = (byte & 0x10u) ? b1 : b0;
                        d[4] = (byte & 0x08u) ? b1 : b0;
                        d[5] = (byte & 0x04u) ? b1 : b0;
                        d[6] = (byte & 0x02u) ? b1 : b0;
                        d[7] = (byte & 0x01u) ? b1 : b0;
                    }
                    for (int64_t x = bytes << 3; x < ancho; x++)
                        alfa[x] = ((fila[x >> 3] >> (7 - (x & 7))) & 1u) ? b1 : b0;
                    return;
                }
            }
        }
        if (rgb && !como_alfa && !f->mascara && !f->indexed) {
            if (f->bpc == 8 && f->componentes == 3 && f->espacio == IM_ESPACIO_RGB && dec_id) {
                memcpy(rgb, fila, (size_t)ancho * 3);
                if (alfa) memset(alfa, 255, (size_t)ancho);
                return;
            }
            if (f->bpc == 8 && f->componentes == 1 && f->espacio == IM_ESPACIO_GRAY && dec_id) {
                uint8_t *d = rgb;
                for (int64_t x = 0; x < ancho; x++, d += 3) {
                    uint8_t v = fila[x];
                    d[0] = d[1] = d[2] = v;
                }
                if (alfa) memset(alfa, 255, (size_t)ancho);
                return;
            }
            if (f->bpc == 1 && f->componentes == 1 && f->espacio == IM_ESPACIO_GRAY) {
                int inv = (f->decodifica && f->n_decodifica >= 2 &&
                           f->decodifica[0] == 1.0 && f->decodifica[1] == 0.0);
                if (dec_id || inv) {
                    uint8_t b0 = inv ? 255u : 0u;
                    uint8_t b1 = inv ? 0u : 255u;
                    int64_t bytes = ancho >> 3;
                    for (int64_t bi = 0; bi < bytes; bi++) {
                        uint8_t byte = fila[bi];
                        uint8_t *d = rgb + (bi << 3) * 3;
                        for (int bit = 7; bit >= 0; bit--, d += 3) {
                            uint8_t v = ((byte >> bit) & 1u) ? b1 : b0;
                            d[0] = d[1] = d[2] = v;
                        }
                    }
                    for (int64_t x = bytes << 3; x < ancho; x++) {
                        uint8_t v = ((fila[x >> 3] >> (7 - (x & 7))) & 1u) ? b1 : b0;
                        uint8_t *d = rgb + 3 * x;
                        d[0] = d[1] = d[2] = v;
                    }
                    if (alfa) memset(alfa, 255, (size_t)ancho);
                    return;
                }
            }
            if (f->bpc == 8 && f->componentes == 4 && f->espacio == IM_ESPACIO_CMYK && dec_id) {
                float u8f[256];
                for (int v = 0; v < 256; v++) u8f[v] = (float)((double)v / 255.0);
                const uint8_t *s = fila;
                uint8_t *d = rgb;
                for (int64_t x = 0; x < ancho; x++, s += 4, d += 3) {
                    float crgb[3];
                    color_cmyk_a_rgb(u8f[s[0]], u8f[s[1]], u8f[s[2]], u8f[s[3]], crgb);
                    d[0] = canal((double)crgb[0]);
                    d[1] = canal((double)crgb[1]);
                    d[2] = canal((double)crgb[2]);
                }
                if (alfa) memset(alfa, 255, (size_t)ancho);
                return;
            }
        }
        if (rgb && !como_alfa && !f->mascara && f->indexed && f->bpc == 8 &&
            !f->decodifica && f->n_entradas > 0 && paleta_rgb) {
            int max_idx = f->n_entradas - 1;
            uint8_t *d = rgb;
            for (int64_t x = 0; x < ancho; x++, d += 3) {
                int idx = fila[x];
                if (idx > max_idx) idx = max_idx;
                d[0] = paleta_rgb[idx][0];
                d[1] = paleta_rgb[idx][1];
                d[2] = paleta_rgb[idx][2];
            }
            if (alfa) memset(alfa, 255, (size_t)ancho);
            return;
        }
        if (f->mascara) {
            int inv = (f->decodifica && f->n_decodifica >= 2 &&
                       f->decodifica[0] == 1.0 && f->decodifica[1] == 0.0);
            if (dec_id || inv) {
                double ca = f->relleno.a;
                if (ca < 0.0) ca = 0.0;
                if (ca > 1.0) ca = 1.0;
                if (rgb) {
                    double inv_ca = ca > 0.0 ? 1.0 / ca : 0.0;
                    uint8_t rr = canal(f->relleno.r * inv_ca);
                    uint8_t rg = canal(f->relleno.g * inv_ca);
                    uint8_t rb = canal(f->relleno.b * inv_ca);
                    uint8_t *d = rgb;
                    for (int64_t x = 0; x < ancho; x++, d += 3) {
                        d[0] = rr;
                        d[1] = rg;
                        d[2] = rb;
                    }
                }
                if (alfa) {
                    uint8_t ca_u8 = canal(ca);
                    uint8_t a0 = inv ? 0u : ca_u8;
                    uint8_t a1 = inv ? ca_u8 : 0u;
                    int64_t bytes = ancho >> 3;
                    for (int64_t bi = 0; bi < bytes; bi++) {
                        uint8_t byte = fila[bi];
                        uint8_t *d = alfa + (bi << 3);
                        d[0] = (byte & 0x80u) ? a1 : a0;
                        d[1] = (byte & 0x40u) ? a1 : a0;
                        d[2] = (byte & 0x20u) ? a1 : a0;
                        d[3] = (byte & 0x10u) ? a1 : a0;
                        d[4] = (byte & 0x08u) ? a1 : a0;
                        d[5] = (byte & 0x04u) ? a1 : a0;
                        d[6] = (byte & 0x02u) ? a1 : a0;
                        d[7] = (byte & 0x01u) ? a1 : a0;
                    }
                    for (int64_t x = bytes << 3; x < ancho; x++)
                        alfa[x] = ((fila[x >> 3] >> (7 - (x & 7))) & 1u) ? a1 : a0;
                }
                return;
            }
        }
    }
    int n = f->componentes;
    if (n < 1) n = 1;
    if (n > IM_MAX_COMP) n = IM_MAX_COMP;
    // Con 8 bits por componente, decodificar() sale de una tabla de 256 y el
    // switch de muestra_bits desaparece del bucle.
    double lut_pila[8][256];
    double (*lut)[256] = NULL;
    int lut_heap = 0;
    int con_lut = f->bpc == 8 && !f->mascara && !f->indexed;
    if (con_lut) {
        if (n <= 8) {
            lut = lut_pila;
        } else {
            lut = a_malloc((size_t)n * sizeof *lut);
            if (lut) lut_heap = 1;
            else con_lut = 0;
        }
        if (con_lut)
            for (int k = 0; k < n; k++)
                for (int v = 0; v < 256; v++) lut[k][v] = decodificar(f, k, (unsigned)v, 8);
    }
    for (int64_t x = 0; x < ancho; x++) {
        if (f->mascara) {
            unsigned m = muestra_bits(fila, x, 1);
            // ISO 32000 §8.9.6.2: el valor ya pasado por /Decode pinta si es 0
            // (por defecto [0 1]: la muestra 0 marca; [1 0] invierte).
            int pintado = decodificar(f, 0, m, 1) < 0.5;
            // El relleno es un color premultiplicado (Color): su alfa es la
            // opacidad (/ca) del esténcil y el color se des-premultiplica
            // porque el dibujo vuelve a premultiplicar por alfa.
            double ca = f->relleno.a;
            if (ca < 0.0) ca = 0.0;
            if (ca > 1.0) ca = 1.0;
            if (rgb) {
                double inv = ca > 0.0 ? 1.0 / ca : 0.0;
                rgb[3 * x] = canal(f->relleno.r * inv);
                rgb[3 * x + 1] = canal(f->relleno.g * inv);
                rgb[3 * x + 2] = canal(f->relleno.b * inv);
            }
            if (alfa) alfa[x] = pintado ? (uint8_t)canal(ca) : 0;
            continue;
        }
        if (f->indexed) {
            // El /Decode de Indexed va en unidades de índice, no normalizado.
            unsigned v = muestra_bits(fila, x, f->bpc);
            int idx;
            if (f->decodifica) {
                double t = (double)v / (double)((1u << f->bpc) - 1u);
                double d = f->decodifica[0] + t * (f->decodifica[1] - f->decodifica[0]);
                idx = (int)(d + 0.5);
            } else {
                idx = (int)v;
            }
            if (idx < 0) idx = 0;
            if (idx >= f->n_entradas) idx = f->n_entradas - 1;
            if (rgb) {
                rgb[3 * x] = paleta_rgb[idx][0];
                rgb[3 * x + 1] = paleta_rgb[idx][1];
                rgb[3 * x + 2] = paleta_rgb[idx][2];
            }
            if (alfa) alfa[x] = clave_apaga(f, &v, 1) ? 0 : 255;
            continue;
        }
        double c[IM_MAX_COMP] = {0.0};
        unsigned crudo[IM_MAX_COMP] = {0};
        if (con_lut) {
            for (int k = 0; k < n; k++) {
                crudo[k] = fila[x * n + k];
                c[k] = lut[k][crudo[k]];
            }
        } else {
            for (int k = 0; k < n; k++) {
                crudo[k] = muestra_bits(fila, x * n + k, f->bpc);
                c[k] = decodificar(f, k, crudo[k], f->bpc);
            }
        }
        int apagado = clave_apaga(f, crudo, n);
        if (como_alfa) {
            uint8_t v = canal(c[0]);
            if (rgb) {
                rgb[3 * x] = v;
                rgb[3 * x + 1] = v;
                rgb[3 * x + 2] = v;
            }
            if (alfa) alfa[x] = apagado ? 0 : v;
            continue;
        }
        if (con_matte) unmatte_muestra(f, c, n, matte_alfa, matte_w, matte_h, x, y, ancho, alto);
        if (rgb) {
            if (f->color_convertir_fn) {
                float cf[IM_MAX_COMP] = {0.0f};
                for (int k = 0; k < n; k++) cf[k] = (float)c[k];
                f->color_convertir_fn(f->color_ctx, cf, n, rgb + 3 * x);
            } else {
                a_rgb(f->espacio, c, rgb + 3 * x);
            }
        }
        if (alfa) alfa[x] = apagado ? 0 : 255;
    }
    if (lut_heap) free(lut);
}

// ================================================================
// Decodificación y reducción
// ================================================================

static AEstado fuente_validar(const FuenteImagen *f) {
    if (!f || f->ancho <= 0 || f->alto <= 0) return A_ERR_FORMATO;
    if (f->ancho > INT32_MAX || f->alto > INT32_MAX) return A_ERR_LIMITE;
    if (!(f->bpc == 1 || f->bpc == 2 || f->bpc == 4 || f->bpc == 8 || f->bpc == 16))
        return A_ERR_FORMATO;
    if (f->mascara) {
        if (f->bpc != 1) return A_ERR_FORMATO;
    } else if (f->color_convertir_fn) {
        if (f->componentes < 1 || f->componentes > IM_MAX_COMP) return A_ERR_FORMATO;
    } else if (!(f->componentes == 1 || f->componentes == 3 || f->componentes == 4)) {
        return A_ERR_FORMATO;
    }
    if (f->indexed) {
        int pcomp = f->color_componentes > 0 ? f->color_componentes : componentes_espacio(f->espacio);
        if (f->componentes != 1 || f->bpc > 8) return A_ERR_FORMATO;
        if (f->n_entradas < 1 || f->n_entradas > 256) return A_ERR_FORMATO;
        if (!f->paleta || pcomp < 1 || pcomp > IM_MAX_COMP) return A_ERR_FORMATO;
        // La paleta la reserva el puente: n_paleta dice cuántos bytes hay.
        if (f->n_paleta < (size_t)f->n_entradas * (size_t)pcomp)
            return A_ERR_FORMATO;
    }
    // /Decode: el puente reserva dos valores por componente usada.
    if (f->decodifica) {
        int nc = f->indexed || f->mascara ? 1 : (f->componentes > 0 ? f->componentes : 1);
        if (f->n_decodifica != 2 * nc) return A_ERR_FORMATO;
    }
    // /Mask de clave de color: dos valores por componente del flujo.
    if (f->clave_color) {
        int nc = f->indexed || f->mascara ? 1 : (f->componentes > 0 ? f->componentes : 1);
        if (f->n_clave_color != 2 * nc) return A_ERR_FORMATO;
    }
    if (f->n_filtros < 0 || f->n_filtros > 4) return A_ERR_FORMATO;
    if (!f->datos && f->n_datos) return A_ERR_FORMATO;
    if (f->predictor != 0 && f->predictor != 1 && f->predictor != 2 &&
        !(f->predictor >= 10 && f->predictor <= 15))
        return A_ERR_FORMATO;
    return A_OK;
}

AEstado imagen_medir(const FuenteImagen *f, CuentaImagen *cuenta) {
    AEstado e = fuente_validar(f);
    if (e != A_OK) return e;
    if (!cuenta) return A_ERR_FORMATO;
    uint64_t ancho = (uint64_t)f->ancho;
    uint64_t alto = (uint64_t)f->alto;
    // ancho y alto <= 2^31-1: el producto no llega a 2^62.
    uint64_t pixeles = ancho * alto;
    uint64_t fila_bytes =
        (ancho * (uint64_t)componentes_flujo(f) * (uint64_t)f->bpc + 7) / 8;
#if SIZE_MAX < UINT64_MAX
    if (fila_bytes > (uint64_t)SIZE_MAX) return A_ERR_LIMITE;
#endif
    if (alto && fila_bytes > UINT64_MAX / alto) return A_ERR_LIMITE;
    cuenta->pixeles = pixeles;
    cuenta->bytes = fila_bytes * alto;
    return A_OK;
}

static AEstado cadena_montar(const FuenteImagen *f, Flujo *flujos, int *n) {
    memset(&flujos[0], 0, sizeof flujos[0]);
    flujos[0].tipo = FL_CRUDO;
    flujos[0].datos = f->datos;
    flujos[0].n = f->n_datos;
    int k = 1;
    for (int i = 0; i < f->n_filtros; i++) {
        TipoFlujo tipo = FL_CRUDO;
        switch (f->filtros[i]) {
        case IM_FILTRO_FLATE:
            tipo = FL_FLATE;
            break;
        case IM_FILTRO_ASCIIHEX:
            tipo = FL_AHX;
            break;
        case IM_FILTRO_ASCII85:
            tipo = FL_A85;
            break;
        case IM_FILTRO_RUNLENGTH:
            tipo = FL_RL;
            break;
        case IM_FILTRO_LZW:
            tipo = FL_LZW;
            break;
        case IM_FILTRO_CRUDO:
        case IM_FILTRO_DCT:
            continue;  // DCT lo abre jpeg_abrir; aquí solo se saltan
        default:
            return A_ERR_LIMITE;  // JPX o desconocido
        }
        memset(&flujos[k], 0, sizeof flujos[k]);
        flujos[k].tipo = tipo;
        flujos[k].base = &flujos[k - 1];
        if (tipo == FL_AHX) {
            flujos[k].u.ahx.alto = -1;  // sin nibble pendiente
        } else if (tipo == FL_LZW) {
            lzw_iniciar(&flujos[k]);
            flujos[k].u.lzw.temprano = f->lzw_sin_temprano ? 0 : 1;
        } else if (tipo == FL_FLATE) {
            flate_iniciar(&flujos[k]);
        }
        k++;
    }
    *n = k;
    return A_OK;
}

// Vuelca una fila de acumuladores. Con premultiplicado el color se sumó como
// R·a y se des-premultiplica con la suma de alfa (así el borde de la máscara no
// arrastra color de píxeles casi transparentes); el alfa es siempre su media.
static int volcar_fila(int64_t ty, int64_t ancho_dst, const uint64_t *acc, const uint64_t *ncelda,
                       int premultiplicado, uint8_t *rgb, uint8_t *alfa) {
    for (int64_t tx = 0; tx < ancho_dst; tx++) {
        uint64_t n = ncelda[tx];
        if (!n) return 0;
        int64_t i = ty * ancho_dst + tx;
        if (rgb) {
            if (premultiplicado) {
                uint64_t a = acc[tx * 4 + 3];
                rgb[i * 3] = a ? (uint8_t)((acc[tx * 4] + a / 2) / a) : 0;
                rgb[i * 3 + 1] = a ? (uint8_t)((acc[tx * 4 + 1] + a / 2) / a) : 0;
                rgb[i * 3 + 2] = a ? (uint8_t)((acc[tx * 4 + 2] + a / 2) / a) : 0;
            } else {
                rgb[i * 3] = (uint8_t)((acc[tx * 4] + n / 2) / n);
                rgb[i * 3 + 1] = (uint8_t)((acc[tx * 4 + 1] + n / 2) / n);
                rgb[i * 3 + 2] = (uint8_t)((acc[tx * 4 + 2] + n / 2) / n);
            }
        }
        if (alfa) alfa[i] = (uint8_t)((acc[tx * 4 + 3] + n / 2) / n);
    }
    return 1;
}

// Suma los tres canales de fila[desde, hasta) (RGB de 8 bits entrelazado) en
// acumuladores de 64 bits: la suma es exacta. NEON con respaldo escalar; el
// acumulador de 16 bits de los carriles se vuelca a 64 antes de desbordar.
static void sumar_rgb(const uint8_t *fila, int64_t desde, int64_t hasta,
                      uint64_t *sr, uint64_t *sg, uint64_t *sb) {
    const uint8_t *p = fila + desde * 3;
    int64_t n = hasta - desde;
    uint64_t r = 0, g = 0, b = 0;
    int64_t i = 0;
#if IMAGEN_NEON
    if (NEON_ACTIVO()) {
        uint16x8_t ar = vdupq_n_u16(0), ag = vdupq_n_u16(0), ab = vdupq_n_u16(0);
        int lote = 0;
        for (; i + 16 <= n; i += 16) {
            uint8x16x3_t v = vld3q_u8(p + i * 3);
            ar = vpadalq_u8(ar, v.val[0]);
            ag = vpadalq_u8(ag, v.val[1]);
            ab = vpadalq_u8(ab, v.val[2]);
            if (++lote == 64) {  // 64 x 510 < 65536: cada carril cabe en 16 bits
                uint16_t t[8];
                vst1q_u16(t, ar);
                for (int k = 0; k < 8; k++) r += t[k];
                vst1q_u16(t, ag);
                for (int k = 0; k < 8; k++) g += t[k];
                vst1q_u16(t, ab);
                for (int k = 0; k < 8; k++) b += t[k];
                ar = vdupq_n_u16(0);
                ag = vdupq_n_u16(0);
                ab = vdupq_n_u16(0);
                lote = 0;
            }
        }
        uint16_t t[8];
        vst1q_u16(t, ar);
        for (int k = 0; k < 8; k++) r += t[k];
        vst1q_u16(t, ag);
        for (int k = 0; k < 8; k++) g += t[k];
        vst1q_u16(t, ab);
        for (int k = 0; k < 8; k++) b += t[k];
    }
#endif
    for (; i < n; i++) {
        r += p[i * 3];
        g += p[i * 3 + 1];
        b += p[i * 3 + 2];
    }
    *sr = r;
    *sg = g;
    *sb = b;
}

// Tope de una fila de origen en memoria: 64 MB. Con /Width mentiroso y un flujo
// corto no se reserva una fila de gigabytes antes de saber que el flujo no da
// ni una; el gigapixel (46.341 px RGB) gasta 139 KB. Cubre las muestras
// empaquetadas y el RGB intermedio de la conversión.
#define IMAGEN_MAX_FILA ((uint64_t)64 << 20)
// JPEG ya desfiltrado cuando hay filtros delante de DCT. ponytail: 256 MiB;
// un JPEG mayor con ASCII/Flate delante se rechaza; el caso habitual (DCT
// solo, puente ya dejó el JPEG en f->datos) no pasa por este tope.
#define IMAGEN_MAX_JPEG ((size_t)256 << 20)

static int filtro_dct_final(const FuenteImagen *f) {
    return f->n_filtros > 0 && f->filtros[f->n_filtros - 1] == IM_FILTRO_DCT;
}

// Vuelca un flujo ya montado a un búfer propio, con tope.
static AEstado flujo_volcar(Flujo *fl, uint8_t **out, size_t *n_out) {
    size_t cap = 4096, n = 0;
    uint8_t *p = a_malloc(cap);
    if (!p) return A_ERR_MEMORIA;
    for (;;) {
        if (n == cap) {
            if (cap >= IMAGEN_MAX_JPEG) {
                free(p);
                return A_ERR_LIMITE;
            }
            size_t ncap = cap * 2;
            if (ncap > IMAGEN_MAX_JPEG) ncap = IMAGEN_MAX_JPEG;
            uint8_t *q = a_realloc(p, ncap);
            if (!q) {
                free(p);
                return A_ERR_MEMORIA;
            }
            p = q;
            cap = ncap;
        }
        size_t k = flujo_leer(fl, p + n, cap - n);
        if (k == 0) break;
        n += k;
    }
    if (n == 0) {
        free(p);
        return A_ERR_FORMATO;
    }
    *out = p;
    *n_out = n;
    return A_OK;
}

// JPEG entrega siempre RGB8. Aplica /Decode, clave de color y, si como_alfa,
// el canal R como cobertura (SMask). CMYK ya viene convertido: un /Decode de
// 8 valores no se puede reaplicar aquí.
static void jpeg_ajustar_fila(const FuenteImagen *f, uint8_t *fila, int64_t ancho,
                              uint8_t *alfa, int como_alfa,
                              const uint8_t *matte_alfa, int matte_w, int matte_h,
                              int64_t y, int64_t alto) {
    int nc = f->componentes;
    if (nc < 1) nc = 1;
    if (nc > 4) nc = 4;
    int con_matte = matte_alfa && f->smask && f->smask->matte && f->smask->n_matte >= nc;
    int ident = decodifica_identidad(f);
    if (ident && !f->clave_color && !como_alfa && !f->color_convertir_fn && !con_matte) {
        if (alfa) memset(alfa, 255, (size_t)ancho);
        return;
    }
    for (int64_t x = 0; x < ancho; x++) {
        uint8_t *p = fila + x * 3;
        unsigned crudo[4] = {p[0], p[1], p[2], 0};
        int nclave = nc == 1 ? 1 : (nc == 3 ? 3 : 0);
        int apagado = nclave ? clave_apaga(f, crudo, nclave) : 0;
        double c[3] = {p[0] / 255.0, p[1] / 255.0, p[2] / 255.0};
        if (!ident && f->decodifica) {
            if (nc == 1) {
                c[0] = c[1] = c[2] = decodificar(f, 0, p[0], 8);
            } else if (nc == 3 && f->n_decodifica >= 6) {
                c[0] = decodificar(f, 0, p[0], 8);
                c[1] = decodificar(f, 1, p[1], 8);
                c[2] = decodificar(f, 2, p[2], 8);
            }
        }
        if (como_alfa) {
            uint8_t v = canal(c[0]);
            p[0] = p[1] = p[2] = v;
            if (alfa) alfa[x] = apagado ? 0 : v;
        } else {
            if (con_matte && (nc == 1 || nc == 3))
                unmatte_muestra(f, c, nc, matte_alfa, matte_w, matte_h, x, y, ancho, alto);
            if (f->color_convertir_fn && (nc == 1 || nc == 3)) {
                float cf[3] = {(float)c[0], (float)c[1], (float)c[2]};
                f->color_convertir_fn(f->color_ctx, cf, nc, p);
                if (alfa) alfa[x] = apagado ? 0 : 255;
            } else if (nc == 1) {
                uint8_t v = canal(c[0]);
                p[0] = p[1] = p[2] = v;
                if (alfa) alfa[x] = apagado ? 0 : 255;
            } else {
                p[0] = canal(c[0]);
                p[1] = canal(c[1]);
                p[2] = canal(c[2]);
                if (alfa) alfa[x] = apagado ? 0 : 255;
            }
        }
    }
}

static AEstado reducir_dct(const FuenteImagen *f, int64_t ancho_dst, int64_t alto_dst,
                           uint8_t *rgb, uint8_t *alfa, int como_alfa, CuentaImagen *cuenta,
                           const uint8_t *matte_alfa, int matte_w, int matte_h) {
    if (f->mascara || f->indexed) return A_ERR_FORMATO;
    for (int i = 0; i < f->n_filtros - 1; i++) {
        ImFiltro t = f->filtros[i];
        if (t == IM_FILTRO_DCT || t == IM_FILTRO_JPX || t == IM_FILTRO_OTRO)
            return A_ERR_LIMITE;
    }

    const uint8_t *jd = f->datos;
    size_t jn = f->n_datos;
    uint8_t *tmp = NULL;
    Flujo *flujos = NULL;
    Jpeg *j = NULL;
    uint8_t *fila = NULL;
    uint8_t *fila_cmyk = NULL;
    uint8_t *fila_alfa = NULL;
    uint64_t *acc = NULL, *ncelda = NULL;
    int64_t *x0 = NULL, *x1 = NULL;
    AEstado res = A_ERR_FORMATO;

    int hay_previo = 0;
    for (int i = 0; i < f->n_filtros - 1; i++)
        if (f->filtros[i] != IM_FILTRO_CRUDO) hay_previo = 1;
    if (hay_previo) {
        FuenteImagen prev = *f;
        prev.n_filtros = f->n_filtros - 1;
        flujos = a_malloc(5 * sizeof(Flujo));
        if (!flujos) {
            res = A_ERR_MEMORIA;
            goto fin_dct;
        }
        int n_flujos = 0;
        res = cadena_montar(&prev, flujos, &n_flujos);
        if (res != A_OK) goto fin_dct;
        res = flujo_volcar(&flujos[n_flujos - 1], &tmp, &jn);
        if (res != A_OK) goto fin_dct;
        jd = tmp;
    }

    j = jpeg_abrir(jd, jn);
    if (!j) {
        res = A_ERR_FORMATO;
        goto fin_dct;
    }
    if (f->dct_color_transform == 1) jpeg_color_transform(j, 0);
    else if (f->dct_color_transform == 2) jpeg_color_transform(j, 1);
    int cmyk_crudo = jpeg_componentes(j) == 4 && f->componentes == 4;
    int jw = jpeg_ancho(j), jh = jpeg_alto(j);
    if (jw <= 0 || jh <= 0 || (uint64_t)jw * (cmyk_crudo ? 4u : 3u) > IMAGEN_MAX_FILA) {
        res = A_ERR_LIMITE;
        goto fin_dct;
    }
    if (jw < ancho_dst || jh < alto_dst) {
        res = A_ERR_FORMATO;
        goto fin_dct;
    }
    if (cuenta) {
        cuenta->pixeles = (uint64_t)jw * (uint64_t)jh;
        cuenta->bytes = cuenta->pixeles * (cmyk_crudo ? 4u : 3u);
    }

    int con_alfa = alfa != NULL;
    int con_matte = matte_alfa && f->smask && f->smask->matte &&
                    f->smask->n_matte >= (f->componentes > 0 ? f->componentes : 1);
    int comun = !cmyk_crudo && decodifica_identidad(f) && !f->clave_color && !como_alfa &&
                !f->color_convertir_fn && !con_matte;
    FuenteImagen fc = *f;
    if (cmyk_crudo) {
        fc.espacio = IM_ESPACIO_CMYK;
        fc.bpc = 8;
        fila_cmyk = a_malloc((size_t)jw * 4);
    }
    fila = a_malloc((size_t)jw * 3);
    if (con_alfa) fila_alfa = a_malloc((size_t)jw);
    acc = a_calloc((size_t)ancho_dst * 4, sizeof(uint64_t));
    ncelda = a_calloc((size_t)ancho_dst, sizeof(uint64_t));
    x0 = a_malloc((size_t)ancho_dst * sizeof(int64_t));
    x1 = a_malloc((size_t)ancho_dst * sizeof(int64_t));
    if ((cmyk_crudo && !fila_cmyk) || !fila || (con_alfa && !fila_alfa) ||
        !acc || !ncelda || !x0 || !x1) {
        res = A_ERR_MEMORIA;
        goto fin_dct;
    }
    for (int64_t tx = 0; tx < ancho_dst; tx++) {
        x0[tx] = tx * jw / ancho_dst;
        x1[tx] = (tx + 1) * jw / ancho_dst;
        if (x1[tx] <= x0[tx]) x1[tx] = x0[tx] + 1;
    }

    res = A_OK;
    int64_t fila_dst = 0;
    int64_t fin_caja = jh / alto_dst;
    for (int y = 0; y < jh; y++) {
        if (y == fin_caja && fila_dst + 1 < alto_dst) {
            if (!volcar_fila(fila_dst, ancho_dst, acc, ncelda, con_alfa && !comun, rgb, alfa)) {
                res = A_ERR_FORMATO;
                break;
            }
            memset(acc, 0, (size_t)ancho_dst * 4 * sizeof(uint64_t));
            memset(ncelda, 0, (size_t)ancho_dst * sizeof(uint64_t));
            fila_dst++;
            fin_caja = (fila_dst + 1) * jh / alto_dst;
        }
        if (cmyk_crudo) {
            if (jpeg_filas_cmyk(j, y, y + 1, fila_cmyk) != 1) {
                res = A_ERR_FORMATO;
                break;
            }
            fila_a_rgb_m(&fc, fila_cmyk, jw, fila, fila_alfa, como_alfa, NULL,
                         matte_alfa, matte_w, matte_h, y, jh);
        } else {
            if (jpeg_filas(j, y, y + 1, fila) != 1) {
                res = A_ERR_FORMATO;
                break;
            }
            if (!comun)
                jpeg_ajustar_fila(f, fila, jw, fila_alfa, como_alfa,
                                  matte_alfa, matte_w, matte_h, y, jh);
        }
        if (comun) {
            for (int64_t tx = 0; tx < ancho_dst; tx++) {
                uint64_t sr, sg, sb;
                sumar_rgb(fila, x0[tx], x1[tx], &sr, &sg, &sb);
                uint64_t *a = acc + tx * 4;
                a[0] += sr;
                a[1] += sg;
                a[2] += sb;
                if (con_alfa) a[3] += 255u * (uint64_t)(x1[tx] - x0[tx]);
                ncelda[tx] += (uint64_t)(x1[tx] - x0[tx]);
            }
        } else if (con_alfa && rgb) {
            for (int64_t tx = 0; tx < ancho_dst; tx++) {
                uint64_t *a = acc + tx * 4;
                uint64_t sr = 0, sg = 0, sb = 0, sa = 0;
                for (int64_t x = x0[tx]; x < x1[tx]; x++) {
                    const uint8_t *p = fila + x * 3;
                    uint64_t pa = fila_alfa[x];
                    sr += (uint64_t)p[0] * pa;
                    sg += (uint64_t)p[1] * pa;
                    sb += (uint64_t)p[2] * pa;
                    sa += pa;
                }
                a[0] += sr;
                a[1] += sg;
                a[2] += sb;
                a[3] += sa;
                ncelda[tx] += (uint64_t)(x1[tx] - x0[tx]);
            }
        } else if (con_alfa) {
            for (int64_t tx = 0; tx < ancho_dst; tx++) {
                uint64_t sa = 0;
                for (int64_t x = x0[tx]; x < x1[tx]; x++) sa += fila_alfa[x];
                acc[tx * 4 + 3] += sa;
                ncelda[tx] += (uint64_t)(x1[tx] - x0[tx]);
            }
        } else {
            for (int64_t tx = 0; tx < ancho_dst; tx++) {
                uint64_t *a = acc + tx * 4;
                uint64_t sr = 0, sg = 0, sb = 0;
                for (int64_t x = x0[tx]; x < x1[tx]; x++) {
                    const uint8_t *p = fila + x * 3;
                    sr += p[0];
                    sg += p[1];
                    sb += p[2];
                }
                a[0] += sr;
                a[1] += sg;
                a[2] += sb;
                ncelda[tx] += (uint64_t)(x1[tx] - x0[tx]);
            }
        }
    }
    if (res == A_OK &&
        !volcar_fila(fila_dst, ancho_dst, acc, ncelda, con_alfa && !comun, rgb, alfa))
        res = A_ERR_FORMATO;

fin_dct:
    jpeg_libre(j);
    free(tmp);
    free(flujos);
    free(fila_cmyk);
    free(fila);
    free(fila_alfa);
    free(acc);
    free(ncelda);
    free(x0);
    free(x1);
    return res;
}

// Decodifica f reduciendo por media de cajas a ancho_dst x alto_dst. Solo
// guarda una fila de origen y los acumuladores de la fila de salida en curso:
// nunca la imagen entera. Las fronteras de cada caja se redondean al píxel
// fuente (división entera) y se suman en 64 bits. Los acumuladores son
// privados de cada fila destino, así que no hay estado compartido: se podrían
// repartir tramos entre hilos sin atómicos y juntarlos al final en orden.
static AEstado reducir_fuente_m(const FuenteImagen *f, int64_t ancho_dst, int64_t alto_dst,
                                uint8_t *rgb, uint8_t *alfa, int como_alfa, CuentaImagen *cuenta,
                                const uint8_t *matte_alfa, int matte_w, int matte_h) {
    AEstado e = fuente_validar(f);
    if (e != A_OK) return e;
    if (ancho_dst < 1) ancho_dst = 1;
    if (alto_dst < 1) alto_dst = 1;
    if (ancho_dst > f->ancho) ancho_dst = f->ancho;
    if (alto_dst > f->alto) alto_dst = f->alto;

    CuentaImagen c;
    e = imagen_medir(f, &c);
    if (e != A_OK) return e;
    if (cuenta) *cuenta = c;
    if (filtro_dct_final(f))
        return reducir_dct(f, ancho_dst, alto_dst, rgb, alfa, como_alfa, cuenta,
                           matte_alfa, matte_w, matte_h);
    for (int i = 0; i < f->n_filtros; i++)
        if (f->filtros[i] == IM_FILTRO_DCT) return A_ERR_LIMITE;

    Flujo *flujos = a_malloc(5 * sizeof(Flujo));
    if (!flujos) return A_ERR_MEMORIA;
    int n_flujos = 0;
    e = cadena_montar(f, flujos, &n_flujos);
    if (e != A_OK) {
        free(flujos);
        return e;
    }

    int64_t fila_bytes = ((int64_t)f->ancho * componentes_flujo(f) * f->bpc + 7) / 8;
    // La fila (muestras y, si hay conversión, su RGB) cabe en el tope: /Width
    // puede mentir y no se reserva del tamaño declarado sin mirar el flujo.
    if ((uint64_t)fila_bytes > IMAGEN_MAX_FILA ||
        (uint64_t)f->ancho * 3 > IMAGEN_MAX_FILA) {
        free(flujos);
        return A_ERR_LIMITE;
    }
    LectorFilas lf;
    e = lf_iniciar(&lf, &flujos[n_flujos - 1], f, fila_bytes);
    if (e != A_OK) {
        free(flujos);
        return e;
    }

    AEstado res = A_ERR_MEMORIA;
    int con_alfa = alfa != NULL;
    int con_matte = matte_alfa && f->smask && f->smask->matte &&
                    f->smask->n_matte >= (f->componentes > 0 ? f->componentes : 1);
    uint8_t paleta_rgb[256][3];
    memset(paleta_rgb, 0, sizeof paleta_rgb);
    if (f->indexed) {
        int nc = f->color_componentes > 0 ? f->color_componentes : componentes_espacio(f->espacio);
        for (int i = 0; i < f->n_entradas; i++) {
            if (f->color_convertir_fn) {
                float compf[IM_MAX_COMP] = {0.0f};
                for (int k = 0; k < nc && k < IM_MAX_COMP; k++)
                    compf[k] = (float)f->paleta[i * nc + k] / 255.0f;
                f->color_convertir_fn(f->color_ctx, compf, nc, paleta_rgb[i]);
            } else {
                double comp[4] = {0.0, 0.0, 0.0, 0.0};
                for (int k = 0; k < nc && k < 4; k++) comp[k] = (double)f->paleta[i * nc + k] / 255.0;
                a_rgb(f->espacio, comp, paleta_rgb[i]);
            }
        }
    }

    // Ruta directa 1:1: evita los acumuladores y el doble pase cuando la
    // resolución destino coincide con la fuente y no hay /Matte.
    if (ancho_dst == f->ancho && alto_dst == f->alto && !matte_alfa) {
        res = A_OK;
        for (int64_t y = 0; y < f->alto; y++) {
            int r = lf_leer(&lf);
            if (r <= 0) {
                res = A_ERR_FORMATO;
                break;
            }
            uint8_t *dst_rgb = rgb ? (rgb + (size_t)y * (size_t)ancho_dst * 3) : NULL;
            uint8_t *dst_alfa = alfa ? (alfa + (size_t)y * (size_t)ancho_dst) : NULL;
            fila_a_rgb_m(f, lf.fila, f->ancho, dst_rgb, dst_alfa, como_alfa, paleta_rgb,
                         NULL, 0, 0, y, f->alto);
        }
        lf_liberar(&lf);
        free(flujos);
        return res;
    }

    // Formato común (RGB de 8 bits, sin máscara, índice, /Decode efectivo ni
    // clave de color): las muestras se suman tal cual, sin materializar una
    // fila RGB intermedia.
    int comun = !f->mascara && !f->indexed && f->bpc == 8 && decodifica_identidad(f) &&
                f->componentes == 3 && f->espacio == IM_ESPACIO_RGB && !f->clave_color &&
                !f->color_convertir_fn && !con_matte;
    uint8_t *fila_rgb = NULL;
    uint8_t *fila_alfa = NULL;
    if (!comun) {
        fila_rgb = a_malloc((size_t)f->ancho * 3);
        if (con_alfa) fila_alfa = a_malloc((size_t)f->ancho);
    }
    uint64_t *acc = a_calloc((size_t)ancho_dst * 4, sizeof(uint64_t));
    uint64_t *ncelda = a_calloc((size_t)ancho_dst, sizeof(uint64_t));
    int64_t *x0 = a_malloc((size_t)ancho_dst * sizeof(int64_t));
    int64_t *x1 = a_malloc((size_t)ancho_dst * sizeof(int64_t));
    double *fila_sum_d = NULL;
    double *acc_d = NULL;
    int usar_caja_frac = (comun && rgb && !con_alfa &&
                          (ancho_dst < f->ancho || alto_dst < f->alto));
    if (usar_caja_frac) {
        fila_sum_d = a_malloc((size_t)ancho_dst * 3 * sizeof(double));
        acc_d = a_calloc((size_t)ancho_dst * 3, sizeof(double));
        if (!fila_sum_d || !acc_d) {
            free(fila_sum_d);
            free(acc_d);
            fila_sum_d = NULL;
            acc_d = NULL;
            usar_caja_frac = 0;
        }
    }
    if ((!comun && (!fila_rgb || (con_alfa && !fila_alfa))) || !acc || !ncelda || !x0 || !x1)
        goto fin;

    for (int64_t tx = 0; tx < ancho_dst; tx++) {
        x0[tx] = tx * f->ancho / ancho_dst;
        x1[tx] = (tx + 1) * f->ancho / ancho_dst;
        if (x1[tx] <= x0[tx]) x1[tx] = x0[tx] + 1;
    }

    res = A_OK;
    if (usar_caja_frac) {
        // Reducción de caja exacta con pesos fraccionarios en los bordes de
        // cada píxel destino: evita el escalonado de fronteras enteras.
        double sx = (double)f->ancho / (double)ancho_dst;
        double sy = (double)f->alto / (double)alto_dst;
        double inv_area = 1.0 / (sx * sy);
        int64_t fila_dst = 0;
        double by1 = sy;
        for (int64_t y = 0; y < f->alto; y++) {
            int r = lf_leer(&lf);
            if (r <= 0) {
                res = A_ERR_FORMATO;
                break;
            }
            const uint8_t *srow = lf.fila;
            double bx0 = 0.0;
            for (int64_t tx = 0; tx < ancho_dst; tx++) {
                double bx1 = (tx + 1 == ancho_dst) ? (double)f->ancho
                                                   : (double)(tx + 1) * sx;
                int64_t ix0 = (int64_t)bx0;
                int64_t ix1 = (int64_t)ceil(bx1);
                if (ix1 > f->ancho) ix1 = f->ancho;
                double sr = 0.0, sg = 0.0, sb = 0.0;
                for (int64_t x = ix0; x < ix1; x++) {
                    double lo = (double)x > bx0 ? (double)x : bx0;
                    double hi = (double)(x + 1) < bx1 ? (double)(x + 1) : bx1;
                    double w = hi - lo;
                    const uint8_t *p = srow + x * 3;
                    sr += (double)p[0] * w;
                    sg += (double)p[1] * w;
                    sb += (double)p[2] * w;
                }
                fila_sum_d[tx * 3] = sr;
                fila_sum_d[tx * 3 + 1] = sg;
                fila_sum_d[tx * 3 + 2] = sb;
                bx0 = bx1;
            }
            double y_hi = (double)(y + 1);
            if (fila_dst + 1 < alto_dst && y_hi > by1) {
                double w0 = by1 - (double)y;
                double w1 = y_hi - by1;
                uint8_t *dst_row = rgb + (size_t)fila_dst * (size_t)ancho_dst * 3;
                for (int64_t tx = 0; tx < ancho_dst; tx++) {
                    double vr = (acc_d[tx * 3] + fila_sum_d[tx * 3] * w0) * inv_area;
                    double vg = (acc_d[tx * 3 + 1] + fila_sum_d[tx * 3 + 1] * w0) * inv_area;
                    double vb = (acc_d[tx * 3 + 2] + fila_sum_d[tx * 3 + 2] * w0) * inv_area;
                    dst_row[tx * 3] = canal(vr / 255.0);
                    dst_row[tx * 3 + 1] = canal(vg / 255.0);
                    dst_row[tx * 3 + 2] = canal(vb / 255.0);
                    acc_d[tx * 3] = fila_sum_d[tx * 3] * w1;
                    acc_d[tx * 3 + 1] = fila_sum_d[tx * 3 + 1] * w1;
                    acc_d[tx * 3 + 2] = fila_sum_d[tx * 3 + 2] * w1;
                }
                fila_dst++;
                by1 = (fila_dst + 1 == alto_dst) ? (double)f->alto
                                                 : (double)(fila_dst + 1) * sy;
            } else {
                for (int64_t tx = 0; tx < ancho_dst * 3; tx++) acc_d[tx] += fila_sum_d[tx];
            }
        }
        if (res == A_OK) {
            uint8_t *dst_row = rgb + (size_t)fila_dst * (size_t)ancho_dst * 3;
            for (int64_t tx = 0; tx < ancho_dst; tx++) {
                dst_row[tx * 3] = canal(acc_d[tx * 3] * inv_area / 255.0);
                dst_row[tx * 3 + 1] = canal(acc_d[tx * 3 + 1] * inv_area / 255.0);
                dst_row[tx * 3 + 2] = canal(acc_d[tx * 3 + 2] * inv_area / 255.0);
            }
        }
        goto fin;
    }

    // Filas por caja con las mismas fronteras que las columnas: la caja ty
    // cubre [ty*alto/alto_dst, (ty+1)*alto/alto_dst). Como alto_dst <= alto,
    // ninguna caja queda vacía.
    int64_t fila_dst = 0;
    int64_t fin_caja = f->alto / alto_dst;
    for (int64_t y = 0; y < f->alto; y++) {
        if (y == fin_caja && fila_dst + 1 < alto_dst) {
            if (!volcar_fila(fila_dst, ancho_dst, acc, ncelda, con_alfa && !comun, rgb, alfa)) {
                res = A_ERR_FORMATO;
                break;
            }
            memset(acc, 0, (size_t)ancho_dst * 4 * sizeof(uint64_t));
            memset(ncelda, 0, (size_t)ancho_dst * sizeof(uint64_t));
            fila_dst++;
            fin_caja = (fila_dst + 1) * f->alto / alto_dst;
        }
        int r = lf_leer(&lf);
        if (r <= 0) {
            res = A_ERR_FORMATO;
            break;
        }
        if (comun) {
            for (int64_t tx = 0; tx < ancho_dst; tx++) {
                uint64_t sr, sg, sb;
                sumar_rgb(lf.fila, x0[tx], x1[tx], &sr, &sg, &sb);
                uint64_t *a = acc + tx * 4;
                a[0] += sr;
                a[1] += sg;
                a[2] += sb;
                if (con_alfa) a[3] += 255u * (uint64_t)(x1[tx] - x0[tx]);
                ncelda[tx] += (uint64_t)(x1[tx] - x0[tx]);
            }
            continue;
        }
        fila_a_rgb_m(f, lf.fila, f->ancho, fila_rgb, fila_alfa, como_alfa, paleta_rgb,
                     matte_alfa, matte_w, matte_h, y, f->alto);
        if (con_alfa && rgb) {
            // Color premultiplicado por el alfa de la muestra; se
            // des-premultiplica al volcar.
            for (int64_t tx = 0; tx < ancho_dst; tx++) {
                uint64_t *a = acc + tx * 4;
                uint64_t sr = 0, sg = 0, sb = 0, sa = 0;
                for (int64_t x = x0[tx]; x < x1[tx]; x++) {
                    const uint8_t *p = fila_rgb + x * 3;
                    uint64_t pa = fila_alfa[x];
                    sr += (uint64_t)p[0] * pa;
                    sg += (uint64_t)p[1] * pa;
                    sb += (uint64_t)p[2] * pa;
                    sa += pa;
                }
                a[0] += sr;
                a[1] += sg;
                a[2] += sb;
                a[3] += sa;
                ncelda[tx] += (uint64_t)(x1[tx] - x0[tx]);
            }
        } else if (con_alfa) {
            for (int64_t tx = 0; tx < ancho_dst; tx++) {
                uint64_t *a = acc + tx * 4;
                uint64_t sa = 0;
                for (int64_t x = x0[tx]; x < x1[tx]; x++) sa += fila_alfa[x];
                a[3] += sa;
                ncelda[tx] += (uint64_t)(x1[tx] - x0[tx]);
            }
        } else {
            for (int64_t tx = 0; tx < ancho_dst; tx++) {
                uint64_t *a = acc + tx * 4;
                uint64_t sr = 0, sg = 0, sb = 0;
                for (int64_t x = x0[tx]; x < x1[tx]; x++) {
                    const uint8_t *p = fila_rgb + x * 3;
                    sr += p[0];
                    sg += p[1];
                    sb += p[2];
                }
                a[0] += sr;
                a[1] += sg;
                a[2] += sb;
                ncelda[tx] += (uint64_t)(x1[tx] - x0[tx]);
            }
        }
    }
    if (res == A_OK &&
        !volcar_fila(fila_dst, ancho_dst, acc, ncelda, con_alfa && !comun, rgb, alfa))
        res = A_ERR_FORMATO;

fin:
    free(fila_sum_d);
    free(acc_d);
    free(fila_rgb);
    free(fila_alfa);
    free(acc);
    free(ncelda);
    free(x0);
    free(x1);
    lf_liberar(&lf);
    free(flujos);
    return res;
}

static AEstado reducir_fuente(const FuenteImagen *f, int64_t ancho_dst, int64_t alto_dst,
                              uint8_t *rgb, uint8_t *alfa, int como_alfa, CuentaImagen *cuenta) {
    return reducir_fuente_m(f, ancho_dst, alto_dst, rgb, alfa, como_alfa, cuenta,
                            NULL, 0, 0);
}

// alfa *= m / 255, redondeado, para cada píxel.
static void multiplicar_alfa(uint8_t *alfa, const uint8_t *m, size_t n) {
    for (size_t i = 0; i < n; i++) alfa[i] = (uint8_t)((alfa[i] * m[i] + 127) / 255);
}

static uint8_t redondo255(double v);

// Re-muestrea un plano RGB (3 B/px) o alfa (1 B/px) de sw x sh a dw x dh.
// bilineal=1 alinea centros de píxel (como imagen_dibujar_reducida);
// bilineal=0 usa vecino más cercano para preservar bordes duros de /Mask.
static void remuestrear_plano(const uint8_t *src, int sw, int sh,
                              uint8_t *dst, int dw, int dh, int canales, int bilineal) {
    if (sw == dw && sh == dh) {
        memcpy(dst, src, (size_t)dw * (size_t)dh * (size_t)canales);
        return;
    }
    if (!bilineal || (sw == 1 && sh == 1)) {
        for (int y = 0; y < dh; y++) {
            int sy = (int)((int64_t)y * sh / dh);
            for (int x = 0; x < dw; x++) {
                int sx = (int)((int64_t)x * sw / dw);
                const uint8_t *p = src + ((size_t)sy * (size_t)sw + (size_t)sx) * (size_t)canales;
                uint8_t *q = dst + ((size_t)y * (size_t)dw + (size_t)x) * (size_t)canales;
                for (int c = 0; c < canales; c++) q[c] = p[c];
            }
        }
        return;
    }
    for (int y = 0; y < dh; y++) {
        double fy = ((double)y + 0.5) * (double)sh / (double)dh - 0.5;
        if (fy < 0.0) fy = 0.0;
        if (fy > (double)(sh - 1)) fy = (double)(sh - 1);
        int y0 = (int)fy, y1 = y0 + 1 < sh ? y0 + 1 : y0;
        double dy = fy - (double)y0, iy = 1.0 - dy;
        for (int x = 0; x < dw; x++) {
            double fx = ((double)x + 0.5) * (double)sw / (double)dw - 0.5;
            if (fx < 0.0) fx = 0.0;
            if (fx > (double)(sw - 1)) fx = (double)(sw - 1);
            int x0 = (int)fx, x1 = x0 + 1 < sw ? x0 + 1 : x0;
            double dx = fx - (double)x0, ix = 1.0 - dx;
            const uint8_t *p00 = src + ((size_t)y0 * (size_t)sw + (size_t)x0) * (size_t)canales;
            const uint8_t *p10 = src + ((size_t)y0 * (size_t)sw + (size_t)x1) * (size_t)canales;
            const uint8_t *p01 = src + ((size_t)y1 * (size_t)sw + (size_t)x0) * (size_t)canales;
            const uint8_t *p11 = src + ((size_t)y1 * (size_t)sw + (size_t)x1) * (size_t)canales;
            uint8_t *q = dst + ((size_t)y * (size_t)dw + (size_t)x) * (size_t)canales;
            for (int c = 0; c < canales; c++) {
                double v = ix * iy * p00[c] + dx * iy * p10[c] +
                           ix * dy * p01[c] + dx * dy * p11[c];
                q[c] = redondo255(v);
            }
        }
    }
}

AEstado imagen_decodificar_con(const FuenteImagen *f, int ancho, int alto,
                               ImagenReducida *salida, CuentaImagen *cuenta) {
    if (!salida) return A_ERR_FORMATO;
    memset(salida, 0, sizeof *salida);
    AEstado e = fuente_validar(f);
    if (e != A_OK) return e;
    if (ancho < 1) ancho = 1;
    if (alto < 1) alto = 1;

    // Cada plano (imagen base, /SMask, /Mask) se reduce a su propia resolución
    // acotada al destino pedido; la salida toma el máximo de ellas (siempre
    // <= ancho x alto), de modo que una máscara fina sobre una imagen pequeña
    // conserva su detalle y una pareja cruzada 1x65536 / 65536x1 no explota.
    int bw = (int64_t)ancho > f->ancho ? (int)f->ancho : ancho;
    int bh = (int64_t)alto > f->alto ? (int)f->alto : alto;
    int ow = bw, oh = bh;
    int sw = 0, sh = 0, mw = 0, mh = 0;
    if (f->smask && f->smask->ancho > 0 && f->smask->alto > 0) {
        sw = (int64_t)ancho > f->smask->ancho ? (int)f->smask->ancho : ancho;
        sh = (int64_t)alto > f->smask->alto ? (int)f->smask->alto : alto;
        if (sw > ow) ow = sw;
        if (sh > oh) oh = sh;
    }
    if (f->mascara_dura && f->mascara_dura->ancho > 0 && f->mascara_dura->alto > 0) {
        mw = (int64_t)ancho > f->mascara_dura->ancho ? (int)f->mascara_dura->ancho : ancho;
        mh = (int64_t)alto > f->mascara_dura->alto ? (int)f->mascara_dura->alto : alto;
        if (mw > ow) ow = mw;
        if (mh > oh) oh = mh;
    }

    uint64_t npix64 = (uint64_t)ow * (uint64_t)oh;
    if (npix64 > SIZE_MAX / 3) return A_ERR_MEMORIA;
    size_t npix = (size_t)npix64;
    uint8_t *rgb = a_malloc(npix * 3);
    uint8_t *alfa = NULL;
    if (!rgb) return A_ERR_MEMORIA;
    if (f->smask || f->mascara || f->mascara_dura || f->clave_color) {
        alfa = a_malloc(npix);
        if (!alfa) {
            free(rgb);
            return A_ERR_MEMORIA;
        }
        memset(alfa, 255, npix);
    }

    CuentaImagen c = {0, 0};
    if (f->smask) {
        if (sw == ow && sh == oh) {
            e = reducir_fuente(f->smask, ow, oh, NULL, alfa, 1, NULL);
        } else if (sw > 0 && sh > 0) {
            uint8_t *tmp = a_malloc((size_t)sw * (size_t)sh);
            if (!tmp) {
                e = A_ERR_MEMORIA;
                goto fin;
            }
            e = reducir_fuente(f->smask, sw, sh, NULL, tmp, 1, NULL);
            if (e == A_OK) remuestrear_plano(tmp, sw, sh, alfa, ow, oh, 1, 1);
            free(tmp);
        } else {
            e = reducir_fuente(f->smask, ow, oh, NULL, alfa, 1, NULL);
        }
        if (e != A_OK) goto fin;
    }
    const uint8_t *matte_alfa = (f->smask && f->smask->matte && f->smask->n_matte > 0)
                                    ? alfa
                                    : NULL;
    if (f->mascara || f->clave_color) {
        size_t bpix = (size_t)bw * (size_t)bh;
        if (bw == ow && bh == oh) {
            uint8_t *propia = a_malloc(npix);
            if (!propia) {
                e = A_ERR_MEMORIA;
                goto fin;
            }
            e = reducir_fuente_m(f, ow, oh, rgb, propia, 0, &c, matte_alfa, ow, oh);
            if (e == A_OK) multiplicar_alfa(alfa, propia, npix);
            free(propia);
        } else {
            uint8_t *brgb = a_malloc(bpix * 3);
            uint8_t *balfa = a_malloc(bpix);
            uint8_t *propia = a_malloc(npix);
            if (!brgb || !balfa || !propia) {
                free(brgb);
                free(balfa);
                free(propia);
                e = A_ERR_MEMORIA;
                goto fin;
            }
            e = reducir_fuente_m(f, bw, bh, brgb, balfa, 0, &c, matte_alfa, ow, oh);
            if (e == A_OK) {
                remuestrear_plano(brgb, bw, bh, rgb, ow, oh, 3, 1);
                remuestrear_plano(balfa, bw, bh, propia, ow, oh, 1, !f->mascara);
                multiplicar_alfa(alfa, propia, npix);
            }
            free(brgb);
            free(balfa);
            free(propia);
        }
        if (e != A_OK) goto fin;
    } else if (bw == ow && bh == oh) {
        e = reducir_fuente_m(f, ow, oh, rgb, NULL, 0, &c, matte_alfa, ow, oh);
        if (e != A_OK) goto fin;
    } else {
        uint8_t *brgb = a_malloc((size_t)bw * (size_t)bh * 3);
        if (!brgb) {
            e = A_ERR_MEMORIA;
            goto fin;
        }
        e = reducir_fuente_m(f, bw, bh, brgb, NULL, 0, &c, matte_alfa, ow, oh);
        if (e == A_OK) remuestrear_plano(brgb, bw, bh, rgb, ow, oh, 3, 1);
        free(brgb);
        if (e != A_OK) goto fin;
    }
    if (f->mascara_dura) {
        // ISO 32000 §8.9.6.4: /Mask es un esténcil implícito de 1 bit
        // (muestra 0 pinta, 1 oculta, respetando su /Decode).
        FuenteImagen md = *f->mascara_dura;
        md.mascara = 1;
        md.bpc = 1;
        md.relleno = (Color){0.f, 0.f, 0.f, 1.f};
        md.color_convertir_fn = NULL;
        md.color_liberar_fn = NULL;
        md.color_ctx = NULL;
        uint8_t *propia = a_malloc(npix);
        if (!propia) {
            e = A_ERR_MEMORIA;
            goto fin;
        }
        memset(propia, 255, npix);
        if (mw == ow && mh == oh) {
            e = reducir_fuente(&md, ow, oh, NULL, propia, 1, NULL);
        } else if (mw > 0 && mh > 0) {
            uint8_t *tmp = a_malloc((size_t)mw * (size_t)mh);
            if (!tmp) {
                free(propia);
                e = A_ERR_MEMORIA;
                goto fin;
            }
            memset(tmp, 255, (size_t)mw * (size_t)mh);
            e = reducir_fuente(&md, mw, mh, NULL, tmp, 1, NULL);
            if (e == A_OK) remuestrear_plano(tmp, mw, mh, propia, ow, oh, 1, 0);
            free(tmp);
        } else {
            e = reducir_fuente(&md, ow, oh, NULL, propia, 1, NULL);
        }
        if (e == A_OK) multiplicar_alfa(alfa, propia, npix);
        free(propia);
        if (e != A_OK) goto fin;
    }

    salida->ancho = ow;
    salida->alto = oh;
    salida->rgb = rgb;
    salida->alfa = alfa;
    rgb = NULL;
    alfa = NULL;
    if (cuenta) *cuenta = c;
fin:
    free(rgb);
    free(alfa);
    return e;
}

AEstado imagen_decodificar(const FuenteImagen *f, int ancho, int alto, ImagenReducida *salida) {
    return imagen_decodificar_con(f, ancho, alto, salida, NULL);
}

void imagen_reducida_liberar(ImagenReducida *im) {
    if (!im) return;
    free(im->rgb);
    free(im->alfa);
    im->rgb = NULL;
    im->alfa = NULL;
    im->ancho = 0;
    im->alto = 0;
}

// ================================================================
// Dibujo bilineal en el lienzo
// ================================================================

static int matriz_inversa(Matriz m, Matriz *inv) {
    // El umbral decide si la matriz es singular, no la escala del dibujo: se
    // normaliza por el elemento mayor de la parte lineal antes de calcular el
    // determinante. Así una imagen legítima de 1e-7 pt de lado (determinante
    // 1e-14) no se descarta, y una de verdad singular (det relativo ~0) sí.
    double escala = fmax(fmax(fabs(m.a), fabs(m.b)), fmax(fabs(m.c), fabs(m.d)));
    if (!(escala > 0) || !isfinite(escala)) return 0;
    double a = m.a / escala, b = m.b / escala, c = m.c / escala, d = m.d / escala;
    double det = a * d - b * c;
    if (!(fabs(det) > 1e-12)) return 0;
    double id = 1.0 / det;
    inv->a = d * id / escala;
    inv->b = -b * id / escala;
    inv->c = -c * id / escala;
    inv->d = a * id / escala;
    inv->e = -(inv->a * m.e + inv->c * m.f);
    inv->f = -(inv->b * m.e + inv->d * m.f);
    return 1;
}

static uint8_t redondo255(double v) {
    if (v <= 0.0) return 0;
    if (v >= 255.0) return 255;
    return (uint8_t)(v + 0.5);
}

// x / 255 redondeado, exacto para 0 <= x <= 65535 y sin división.
static inline unsigned div255(unsigned x) {
    return (x + 128u + ((x + 128u) >> 8)) >> 8;
}

// Parte y de la interpolación: las dos filas vecinas y sus pesos. Se resuelve
// una vez por fila destino cuando la transformación no gira (inv.b == 0) y
// una vez por píxel cuando sí.
typedef struct {
    size_t fila0, fila1;  // inicio de las dos filas
    double dy, iy;       // peso de la fila inferior y su complemento
} FilaBilin;

static void fila_bilin(const ImagenReducida *im, double sy, FilaBilin *fb) {
    double fy = floor(sy);
    int y0 = (int)fy, y1 = y0 + 1;
    fb->dy = sy - fy;
    fb->iy = 1.0 - fb->dy;
    if (y0 < 0) y0 = 0;
    if (y0 > im->alto - 1) y0 = im->alto - 1;
    if (y1 < 0) y1 = 0;
    if (y1 > im->alto - 1) y1 = im->alto - 1;
    fb->fila0 = (size_t)y0 * (size_t)im->ancho;
    fb->fila1 = (size_t)y1 * (size_t)im->ancho;
}

// Interpola en x con la parte y ya resuelta. Si alfa no es NULL, interpola
// premultiplicado (R·a, G·a, B·a y a) y des-premultiplica: sin halo de color en
// los bordes del /SMask. Con alfa NULL no se toca la máscara.
static inline void bilineal_x(const ImagenReducida *im, const FilaBilin *fb, double sx,
                              uint8_t *rgb, int *alfa) {
    double fx = floor(sx);
    int x0 = (int)fx, x1 = x0 + 1;
    double dx = sx - fx;
    if (x0 < 0) x0 = 0;
    if (x0 > im->ancho - 1) x0 = im->ancho - 1;
    if (x1 < 0) x1 = 0;
    if (x1 > im->ancho - 1) x1 = im->ancho - 1;
    double ix = 1.0 - dx;
    double w00 = ix * fb->iy, w10 = dx * fb->iy;
    double w01 = ix * fb->dy, w11 = dx * fb->dy;
    size_t i00 = (fb->fila0 + (size_t)x0) * 3, i10 = (fb->fila0 + (size_t)x1) * 3;
    size_t i01 = (fb->fila1 + (size_t)x0) * 3, i11 = (fb->fila1 + (size_t)x1) * 3;
    if (alfa) {
        size_t a00 = fb->fila0 + (size_t)x0, a10 = fb->fila0 + (size_t)x1;
        size_t a01 = fb->fila1 + (size_t)x0, a11 = fb->fila1 + (size_t)x1;
        double suma = w00 * im->alfa[a00] + w10 * im->alfa[a10] +
                      w01 * im->alfa[a01] + w11 * im->alfa[a11];
        *alfa = (int)redondo255(suma);
        if (suma < 0.5) {
            rgb[0] = rgb[1] = rgb[2] = 0;
            *alfa = 0;
            return;
        }
        double inv = 1.0 / suma;
        for (int c = 0; c < 3; c++)
            rgb[c] = redondo255((w00 * im->rgb[i00 + c] * im->alfa[a00] +
                                 w10 * im->rgb[i10 + c] * im->alfa[a10] +
                                 w01 * im->rgb[i01 + c] * im->alfa[a01] +
                                 w11 * im->rgb[i11 + c] * im->alfa[a11]) * inv);
    } else {
        for (int c = 0; c < 3; c++)
            rgb[c] = redondo255(w00 * im->rgb[i00 + c] + w10 * im->rgb[i10 + c] +
                                w01 * im->rgb[i01 + c] + w11 * im->rgb[i11 + c]);
    }
}

// Compone un píxel ya muestreado (alfa premultiplicado) sobre el lienzo.
static inline void componer_pixel(uint8_t *datos8, float *datosf, int paso, int px, int py,
                                  const uint8_t src[3], int a) {
    if (a <= 0) return;
    unsigned sa = (unsigned)a;
    unsigned sr = div255((unsigned)src[0] * sa);
    unsigned sg = div255((unsigned)src[1] * sa);
    unsigned sb = div255((unsigned)src[2] * sa);
    if (datos8) {
        uint8_t *d = datos8 + (size_t)py * (size_t)paso + (size_t)px * 4;
        unsigned resto = 255u - sa;
        d[0] = (uint8_t)(sr + div255((unsigned)d[0] * resto));
        d[1] = (uint8_t)(sg + div255((unsigned)d[1] * resto));
        d[2] = (uint8_t)(sb + div255((unsigned)d[2] * resto));
        d[3] = (uint8_t)(sa + div255((unsigned)d[3] * resto));
    } else {
        float *d = datosf + (size_t)py * (size_t)(paso / 4) + (size_t)px * 4;
        float fa = (float)sa / 255.0f;
        float resto = 1.0f - fa;
        d[0] = (float)sr / 255.0f + d[0] * resto;
        d[1] = (float)sg / 255.0f + d[1] * resto;
        d[2] = (float)sb / 255.0f + d[2] * resto;
        d[3] = fa + d[3] * resto;
    }
}

// Tramo 1D exacto para promediado por cajas con pesos de área.
typedef struct {
    int i0, i1;
    float w0, w1;
    float inv_sum;
    float cov;
} BoxSpan;

static BoxSpan calcula_box_span(double s0, double s1, int dim, double cov) {
    BoxSpan sp;
    sp.cov = (float)cov;
    if (s0 > s1) {
        double tmp = s0;
        s0 = s1;
        s1 = tmp;
    }
    if (s0 < 0.0) s0 = 0.0;
    if (s1 > (double)dim) s1 = (double)dim;
    if (!(s1 > s0)) {
        int ix = (int)floor(s0);
        if (ix < 0) ix = 0;
        if (ix >= dim) ix = dim - 1;
        sp.i0 = ix;
        sp.i1 = ix;
        sp.w0 = 1.0f;
        sp.w1 = 0.0f;
        sp.inv_sum = 1.0f;
        return sp;
    }
    int i0 = (int)floor(s0);
    int i1 = (int)ceil(s1) - 1;
    if (i0 < 0) i0 = 0;
    if (i0 >= dim) i0 = dim - 1;
    if (i1 < i0) i1 = i0;
    if (i1 >= dim) i1 = dim - 1;
    sp.i0 = i0;
    sp.i1 = i1;
    if (i0 == i1) {
        sp.w0 = 1.0f;
        sp.w1 = 0.0f;
        sp.inv_sum = 1.0f;
    } else {
        double w0 = (double)(i0 + 1) - s0;
        double w1 = s1 - (double)i1;
        if (w0 < 0.0) w0 = 0.0;
        if (w0 > 1.0) w0 = 1.0;
        if (w1 < 0.0) w1 = 0.0;
        if (w1 > 1.0) w1 = 1.0;
        double sum = w0 + w1 + (double)(i1 - i0 - 1);
        if (!(sum > 0.0)) {
            sp.i1 = i0;
            sp.w0 = 1.0f;
            sp.w1 = 0.0f;
            sp.inv_sum = 1.0f;
        } else {
            sp.w0 = (float)w0;
            sp.w1 = (float)w1;
            sp.inv_sum = (float)(1.0 / sum);
        }
    }
    return sp;
}

typedef struct {
    const ImagenReducida *im;
    const BoxSpan *xspans;
    uint8_t *datos8;
    float *datosf;
    int paso;
    int px0, py0, rw, rh;
    double y0, y1;
    double inv_d, inv_f;
    int con_alfa;
    int fina_y;  // alto dibujado < 1 px: todo píxel tocado se pinta entero
    _Atomic int err_mem;
} TareaBox;

static void box_franja(void *vctx, int idx, int partes) {
    TareaBox *t = vctx;
    Franja fr = franja_de(idx, partes, t->rh);
    int r_ini = t->py0 + (int)fr.inicio;
    int r_fin = t->py0 + (int)fr.fin;
    if (r_ini >= r_fin) return;

    const ImagenReducida *im = t->im;
    const BoxSpan *xs = t->xspans;
    int rw = t->rw;
    int sw = im->ancho;
    int sh = im->alto;
    int con_alfa = t->con_alfa;
    size_t n_acc = (size_t)rw * (con_alfa ? 4u : 3u);

    float stack_acc[2048];
    float *acc = (n_acc <= 2048u) ? stack_acc : a_malloc(n_acc * sizeof(float));
    if (!acc) {
        atomic_store_explicit(&t->err_mem, 1, memory_order_relaxed);
        return;
    }

    for (int py = r_ini; py < r_fin; py++) {
        double dy0 = (double)py > t->y0 ? (double)py : t->y0;
        double dy1 = (double)(py + 1) < t->y1 ? (double)(py + 1) : t->y1;
        double cov_y = dy1 > dy0 ? dy1 - dy0 : 0.0;
        if (cov_y <= 0.0) continue;
        if (cov_y > 1.0) cov_y = 1.0;
        if (t->fina_y) cov_y = 1.0;

        double sya = (1.0 - (t->inv_d * dy0 + t->inv_f)) * (double)sh;
        double syb = (1.0 - (t->inv_d * dy1 + t->inv_f)) * (double)sh;
        BoxSpan ys = calcula_box_span(sya, syb, sh, cov_y);

        memset(acc, 0, n_acc * sizeof(float));
        if (!con_alfa) {
            for (int jy = ys.i0; jy <= ys.i1; jy++) {
                float wy = (jy == ys.i0) ? ys.w0 : ((jy == ys.i1) ? ys.w1 : 1.0f);
                const uint8_t *row_rgb = im->rgb + (size_t)jy * (size_t)sw * 3u;
                for (int px = 0; px < rw; px++) {
                    const BoxSpan *x = &xs[px];
                    float sr, sg, sb;
                    if (x->i0 == x->i1) {
                        const uint8_t *p = row_rgb + (size_t)x->i0 * 3u;
                        sr = (float)p[0];
                        sg = (float)p[1];
                        sb = (float)p[2];
                    } else {
                        const uint8_t *p0 = row_rgb + (size_t)x->i0 * 3u;
                        const uint8_t *p1 = row_rgb + (size_t)x->i1 * 3u;
                        uint32_t mr = 0, mg = 0, mb = 0;
                        for (int ix = x->i0 + 1; ix < x->i1; ix++) {
                            const uint8_t *pm = row_rgb + (size_t)ix * 3u;
                            mr += pm[0];
                            mg += pm[1];
                            mb += pm[2];
                        }
                        sr = x->w0 * (float)p0[0] + (float)mr + x->w1 * (float)p1[0];
                        sg = x->w0 * (float)p0[1] + (float)mg + x->w1 * (float)p1[1];
                        sb = x->w0 * (float)p0[2] + (float)mb + x->w1 * (float)p1[2];
                    }
                    float *dst = acc + (size_t)px * 3u;
                    dst[0] += wy * sr;
                    dst[1] += wy * sg;
                    dst[2] += wy * sb;
                }
            }
            uint8_t *fila8 = t->datos8
                                 ? (t->datos8 + (size_t)py * (size_t)t->paso + (size_t)t->px0 * 4u)
                                 : NULL;
            for (int px = 0; px < rw; px++) {
                float cov = ys.cov * xs[px].cov;
                if (cov <= 0.0f) continue;
                float inv_area = ys.inv_sum * xs[px].inv_sum;
                const float *s = acc + (size_t)px * 3u;
                uint8_t src[3] = {
                    redondo255((double)(s[0] * inv_area)),
                    redondo255((double)(s[1] * inv_area)),
                    redondo255((double)(s[2] * inv_area)),
                };
                int a = (cov >= 1.0f - 1e-6f) ? 255 : (int)redondo255((double)(cov * 255.0f));
                if (fila8 && a == 255) {
                    uint8_t *d = fila8 + (size_t)px * 4u;
                    d[0] = src[0];
                    d[1] = src[1];
                    d[2] = src[2];
                    d[3] = 255;
                } else {
                    componer_pixel(t->datos8, t->datosf, t->paso, t->px0 + px, py, src, a);
                }
            }
        } else {
            for (int jy = ys.i0; jy <= ys.i1; jy++) {
                float wy = (jy == ys.i0) ? ys.w0 : ((jy == ys.i1) ? ys.w1 : 1.0f);
                const uint8_t *row_rgb = im->rgb + (size_t)jy * (size_t)sw * 3u;
                const uint8_t *row_a = im->alfa + (size_t)jy * (size_t)sw;
                for (int px = 0; px < rw; px++) {
                    const BoxSpan *x = &xs[px];
                    float sr, sg, sb, sa;
                    if (x->i0 == x->i1) {
                        const uint8_t *p = row_rgb + (size_t)x->i0 * 3u;
                        float a0 = (float)row_a[x->i0];
                        sr = (float)p[0] * a0;
                        sg = (float)p[1] * a0;
                        sb = (float)p[2] * a0;
                        sa = a0;
                    } else {
                        const uint8_t *p0 = row_rgb + (size_t)x->i0 * 3u;
                        const uint8_t *p1 = row_rgb + (size_t)x->i1 * 3u;
                        float a0 = x->w0 * (float)row_a[x->i0];
                        float a1 = x->w1 * (float)row_a[x->i1];
                        uint64_t mr = 0, mg = 0, mb = 0, ma = 0;
                        for (int ix = x->i0 + 1; ix < x->i1; ix++) {
                            const uint8_t *pm = row_rgb + (size_t)ix * 3u;
                            uint64_t am = row_a[ix];
                            mr += (uint64_t)pm[0] * am;
                            mg += (uint64_t)pm[1] * am;
                            mb += (uint64_t)pm[2] * am;
                            ma += am;
                        }
                        sr = a0 * (float)p0[0] + (float)mr + a1 * (float)p1[0];
                        sg = a0 * (float)p0[1] + (float)mg + a1 * (float)p1[1];
                        sb = a0 * (float)p0[2] + (float)mb + a1 * (float)p1[2];
                        sa = a0 + (float)ma + a1;
                    }
                    float *dst = acc + (size_t)px * 4u;
                    dst[0] += wy * sr;
                    dst[1] += wy * sg;
                    dst[2] += wy * sb;
                    dst[3] += wy * sa;
                }
            }
            for (int px = 0; px < rw; px++) {
                float cov = ys.cov * xs[px].cov;
                if (cov <= 0.0f) continue;
                const float *s = acc + (size_t)px * 4u;
                double sum_a = (double)s[3];
                if (sum_a <= 0.0) continue;
                double inv_area = (double)ys.inv_sum * (double)xs[px].inv_sum;
                double avg_a = sum_a * inv_area;
                int a = (int)redondo255(avg_a * (double)cov);
                if (a <= 0 || avg_a < 0.5) continue;
                double inv_s = 1.0 / sum_a;
                uint8_t src[3] = {
                    redondo255((double)s[0] * inv_s),
                    redondo255((double)s[1] * inv_s),
                    redondo255((double)s[2] * inv_s),
                };
                componer_pixel(t->datos8, t->datosf, t->paso, t->px0 + px, py, src, a);
            }
        }
    }
    if (acc != stack_acc) free(acc);
}

// Parámetros horizontales precalculados en punto fijo Q15 para bilineal alineado.
typedef struct {
    int x0, x1;
    uint16_t fx;   // 0..32768
    uint16_t cov;  // 0..32768
} BilinCol;

typedef struct {
    const ImagenReducida *im;
    const BilinCol *cols;
    uint8_t *datos8;
    float *datosf;
    int paso;
    int px0, py0, rw, rh;
    double y0, y1;
    double inv_d, inv_f;
    int con_alfa;
    int fina_y;
} TareaBilin;

static void bilin_franja(void *vctx, int idx, int partes) {
    TareaBilin *t = vctx;
    Franja fr = franja_de(idx, partes, t->rh);
    int r_ini = t->py0 + (int)fr.inicio;
    int r_fin = t->py0 + (int)fr.fin;
    if (r_ini >= r_fin) return;

    const ImagenReducida *im = t->im;
    const BilinCol *cols = t->cols;
    int rw = t->rw;
    int sw = im->ancho;
    int sh = im->alto;
    int con_alfa = t->con_alfa;

    for (int py = r_ini; py < r_fin; py++) {
        double dy0 = (double)py > t->y0 ? (double)py : t->y0;
        double dy1 = (double)(py + 1) < t->y1 ? (double)(py + 1) : t->y1;
        double cov_y = dy1 > dy0 ? dy1 - dy0 : 0.0;
        if (cov_y <= 0.0) continue;
        if (cov_y > 1.0) cov_y = 1.0;
        if (t->fina_y) cov_y = 1.0;
        uint32_t cy = (uint32_t)(cov_y * 32768.0 + 0.5);
        if (cy > 32768u) cy = 32768u;
        if (cy == 0u) continue;

        double vy = t->inv_d * (0.5 * (dy0 + dy1)) + t->inv_f;
        double sy = (1.0 - vy) * (double)sh - 0.5;
        double fyf = floor(sy);
        int iy0 = (int)fyf, iy1 = iy0 + 1;
        uint32_t fy = (uint32_t)((sy - fyf) * 32768.0 + 0.5);
        if (fy > 32768u) fy = 32768u;
        uint32_t iy = 32768u - fy;
        if (iy0 < 0) iy0 = 0;
        if (iy0 >= sh) iy0 = sh - 1;
        if (iy1 < 0) iy1 = 0;
        if (iy1 >= sh) iy1 = sh - 1;

        const uint8_t *row0 = im->rgb + (size_t)iy0 * (size_t)sw * 3u;
        const uint8_t *row1 = im->rgb + (size_t)iy1 * (size_t)sw * 3u;

        if (!con_alfa) {
            uint8_t *fila8 = t->datos8
                                 ? (t->datos8 + (size_t)py * (size_t)t->paso + (size_t)t->px0 * 4u)
                                 : NULL;
            if (fila8 && cy == 32768u) {
                int prev_x0 = -1, prev_x1 = -1;
                const uint8_t *p00 = row0, *p10 = row0, *p01 = row1, *p11 = row1;
                int px = 0;
                while (px < rw && cols[px].cov == 0u) px++;
                // Borde izquierdo parcial.
                if (px < rw && cols[px].cov != 32768u) {
                    const BilinCol *c = &cols[px];
                    uint32_t fx = c->fx, ix = 32768u - fx;
                    p00 = row0 + (size_t)c->x0 * 3u;
                    p10 = row0 + (size_t)c->x1 * 3u;
                    p01 = row1 + (size_t)c->x0 * 3u;
                    p11 = row1 + (size_t)c->x1 * 3u;
                    prev_x0 = c->x0;
                    prev_x1 = c->x1;
                    uint32_t r0 = (uint32_t)p00[0] * ix + (uint32_t)p10[0] * fx;
                    uint32_t r1 = (uint32_t)p01[0] * ix + (uint32_t)p11[0] * fx;
                    uint32_t g0 = (uint32_t)p00[1] * ix + (uint32_t)p10[1] * fx;
                    uint32_t g1 = (uint32_t)p01[1] * ix + (uint32_t)p11[1] * fx;
                    uint32_t b0 = (uint32_t)p00[2] * ix + (uint32_t)p10[2] * fx;
                    uint32_t b1 = (uint32_t)p01[2] * ix + (uint32_t)p11[2] * fx;
                    uint8_t src[3] = {
                        (uint8_t)(((uint64_t)r0 * iy + (uint64_t)r1 * fy + (1ULL << 29)) >> 30),
                        (uint8_t)(((uint64_t)g0 * iy + (uint64_t)g1 * fy + (1ULL << 29)) >> 30),
                        (uint8_t)(((uint64_t)b0 * iy + (uint64_t)b1 * fy + (1ULL << 29)) >> 30),
                    };
                    int a = (int)((c->cov * 255u + 16384u) >> 15);
                    componer_pixel(t->datos8, t->datosf, t->paso, t->px0 + px, py, src, a);
                    px++;
                }
                // Tramo central opaco (sin rama de cobertura por píxel).
                for (; px < rw && cols[px].cov == 32768u; px++) {
                    const BilinCol *c = &cols[px];
                    uint32_t fx = c->fx;
                    uint32_t ix = 32768u - fx;
                    uint32_t r0, r1, g0, g1, b0, b1;
                    if (c->x0 != prev_x0 || c->x1 != prev_x1) {
                        p00 = row0 + (size_t)c->x0 * 3u;
                        p10 = row0 + (size_t)c->x1 * 3u;
                        p01 = row1 + (size_t)c->x0 * 3u;
                        p11 = row1 + (size_t)c->x1 * 3u;
                        prev_x0 = c->x0;
                        prev_x1 = c->x1;
                    }
                    if (c->x0 == c->x1) {
                        r0 = (uint32_t)p00[0] << 15;
                        r1 = (uint32_t)p01[0] << 15;
                        g0 = (uint32_t)p00[1] << 15;
                        g1 = (uint32_t)p01[1] << 15;
                        b0 = (uint32_t)p00[2] << 15;
                        b1 = (uint32_t)p01[2] << 15;
                    } else {
                        r0 = (uint32_t)p00[0] * ix + (uint32_t)p10[0] * fx;
                        r1 = (uint32_t)p01[0] * ix + (uint32_t)p11[0] * fx;
                        g0 = (uint32_t)p00[1] * ix + (uint32_t)p10[1] * fx;
                        g1 = (uint32_t)p01[1] * ix + (uint32_t)p11[1] * fx;
                        b0 = (uint32_t)p00[2] * ix + (uint32_t)p10[2] * fx;
                        b1 = (uint32_t)p01[2] * ix + (uint32_t)p11[2] * fx;
                    }
                    uint8_t *d = fila8 + (size_t)px * 4u;
                    d[0] = (uint8_t)(((uint64_t)r0 * iy + (uint64_t)r1 * fy + (1ULL << 29)) >> 30);
                    d[1] = (uint8_t)(((uint64_t)g0 * iy + (uint64_t)g1 * fy + (1ULL << 29)) >> 30);
                    d[2] = (uint8_t)(((uint64_t)b0 * iy + (uint64_t)b1 * fy + (1ULL << 29)) >> 30);
                    d[3] = 255;
                }
                // Resto (borde derecho parcial).
                for (; px < rw; px++) {
                    const BilinCol *c = &cols[px];
                    uint32_t cx = c->cov;
                    if (cx == 0u) continue;
                    uint32_t fx = c->fx, ix = 32768u - fx;
                    p00 = row0 + (size_t)c->x0 * 3u;
                    p10 = row0 + (size_t)c->x1 * 3u;
                    p01 = row1 + (size_t)c->x0 * 3u;
                    p11 = row1 + (size_t)c->x1 * 3u;
                    uint32_t r0 = (uint32_t)p00[0] * ix + (uint32_t)p10[0] * fx;
                    uint32_t r1 = (uint32_t)p01[0] * ix + (uint32_t)p11[0] * fx;
                    uint32_t g0 = (uint32_t)p00[1] * ix + (uint32_t)p10[1] * fx;
                    uint32_t g1 = (uint32_t)p01[1] * ix + (uint32_t)p11[1] * fx;
                    uint32_t b0 = (uint32_t)p00[2] * ix + (uint32_t)p10[2] * fx;
                    uint32_t b1 = (uint32_t)p01[2] * ix + (uint32_t)p11[2] * fx;
                    uint8_t src[3] = {
                        (uint8_t)(((uint64_t)r0 * iy + (uint64_t)r1 * fy + (1ULL << 29)) >> 30),
                        (uint8_t)(((uint64_t)g0 * iy + (uint64_t)g1 * fy + (1ULL << 29)) >> 30),
                        (uint8_t)(((uint64_t)b0 * iy + (uint64_t)b1 * fy + (1ULL << 29)) >> 30),
                    };
                    if (cx == 32768u) {
                        uint8_t *d = fila8 + (size_t)px * 4u;
                        d[0] = src[0];
                        d[1] = src[1];
                        d[2] = src[2];
                        d[3] = 255;
                    } else {
                        int a = (int)((cx * 255u + 16384u) >> 15);
                        componer_pixel(t->datos8, t->datosf, t->paso, t->px0 + px, py, src, a);
                    }
                }
            } else {
                for (int px = 0; px < rw; px++) {
                    const BilinCol *c = &cols[px];
                    uint32_t cx = c->cov;
                    if (cx == 0u) continue;
                    uint32_t fx = c->fx;
                    uint32_t ix = 32768u - fx;
                    const uint8_t *p00 = row0 + (size_t)c->x0 * 3u;
                    const uint8_t *p10 = row0 + (size_t)c->x1 * 3u;
                    const uint8_t *p01 = row1 + (size_t)c->x0 * 3u;
                    const uint8_t *p11 = row1 + (size_t)c->x1 * 3u;
                    uint32_t r0 = (uint32_t)p00[0] * ix + (uint32_t)p10[0] * fx;
                    uint32_t r1 = (uint32_t)p01[0] * ix + (uint32_t)p11[0] * fx;
                    uint32_t g0 = (uint32_t)p00[1] * ix + (uint32_t)p10[1] * fx;
                    uint32_t g1 = (uint32_t)p01[1] * ix + (uint32_t)p11[1] * fx;
                    uint32_t b0 = (uint32_t)p00[2] * ix + (uint32_t)p10[2] * fx;
                    uint32_t b1 = (uint32_t)p01[2] * ix + (uint32_t)p11[2] * fx;
                    uint8_t src[3] = {
                        (uint8_t)(((uint64_t)r0 * iy + (uint64_t)r1 * fy + (1ULL << 29)) >> 30),
                        (uint8_t)(((uint64_t)g0 * iy + (uint64_t)g1 * fy + (1ULL << 29)) >> 30),
                        (uint8_t)(((uint64_t)b0 * iy + (uint64_t)b1 * fy + (1ULL << 29)) >> 30),
                    };
                    uint32_t cov = (uint32_t)(((uint64_t)cx * cy + 16384u) >> 15);
                    int a = (int)((cov * 255u + 16384u) >> 15);
                    componer_pixel(t->datos8, t->datosf, t->paso, t->px0 + px, py, src, a);
                }
            }
        } else {
            const uint8_t *arow0 = im->alfa + (size_t)iy0 * (size_t)sw;
            const uint8_t *arow1 = im->alfa + (size_t)iy1 * (size_t)sw;
            for (int px = 0; px < rw; px++) {
                const BilinCol *c = &cols[px];
                uint32_t cx = c->cov;
                if (cx == 0u) continue;
                uint32_t fx = c->fx;
                uint32_t ix = 32768u - fx;
                uint64_t wa00 = (uint64_t)ix * iy * arow0[c->x0];
                uint64_t wa10 = (uint64_t)fx * iy * arow0[c->x1];
                uint64_t wa01 = (uint64_t)ix * fy * arow1[c->x0];
                uint64_t wa11 = (uint64_t)fx * fy * arow1[c->x1];
                uint64_t sum_a = wa00 + wa10 + wa01 + wa11;
                if (sum_a < (1ULL << 29)) continue;
                uint32_t cov = (uint32_t)(((uint64_t)cx * cy + 16384u) >> 15);
                int a = (cov == 32768u)
                            ? (int)((sum_a + (1ULL << 29)) >> 30)
                            : (int)((sum_a * (uint64_t)cov + (1ULL << 44)) >> 45);
                if (a <= 0) continue;
                if (a > 255) a = 255;
                const uint8_t *p00 = row0 + (size_t)c->x0 * 3u;
                const uint8_t *p10 = row0 + (size_t)c->x1 * 3u;
                const uint8_t *p01 = row1 + (size_t)c->x0 * 3u;
                const uint8_t *p11 = row1 + (size_t)c->x1 * 3u;
                uint64_t half_a = sum_a >> 1;
                uint8_t src[3] = {
                    (uint8_t)((wa00 * p00[0] + wa10 * p10[0] + wa01 * p01[0] + wa11 * p11[0] + half_a) / sum_a),
                    (uint8_t)((wa00 * p00[1] + wa10 * p10[1] + wa01 * p01[1] + wa11 * p11[1] + half_a) / sum_a),
                    (uint8_t)((wa00 * p00[2] + wa10 * p10[2] + wa01 * p01[2] + wa11 * p11[2] + half_a) / sum_a),
                };
                componer_pixel(t->datos8, t->datosf, t->paso, t->px0 + px, py, src, a);
            }
        }
    }
}

typedef struct {
    const ImagenReducida *im;
    uint8_t *datos8;
    float *datosf;
    int paso;
    int px0, py0, px1, py1;
    Matriz inv;
    int con_alfa;
    int fina;
} TareaGen;

static void gen_franja(void *vctx, int idx, int partes) {
    TareaGen *t = vctx;
    Franja fr = franja_de(idx, partes, t->py1 - t->py0);
    int r_ini = t->py0 + (int)fr.inicio;
    int r_fin = t->py0 + (int)fr.fin;
    const ImagenReducida *im = t->im;
    int fila_fija = t->inv.b == 0.0;
    int py, px;
    if (r_ini >= r_fin) return;
    for (py = r_ini; py < r_fin; py++) {
        double vx = t->inv.a * (t->px0 + 0.5) + t->inv.c * (py + 0.5) + t->inv.e;
        double vy = t->inv.b * (t->px0 + 0.5) + t->inv.d * (py + 0.5) + t->inv.f;
        FilaBilin fb = {0, 0, 0.0, 0.0};
        if (fila_fija && !t->fina && (vy < 0.0 || vy > 1.0)) continue;
        if (fila_fija) {
            double sy = vy;
            if (t->fina) {
                if (sy < 0.0) sy = 0.0;
                if (sy > 1.0) sy = 1.0;
            }
            fila_bilin(im, (1.0 - sy) * im->alto - 0.5, &fb);
        }
        for (px = t->px0; px < t->px1; px++, vx += t->inv.a, vy += t->inv.b) {
            double sx = vx, sy = vy;
            uint8_t src[3];
            int a = 255;
            if (sx < 0.0 || sx > 1.0 || sy < 0.0 || sy > 1.0) {
                if (!t->fina) continue;
                if (sx < 0.0) sx = 0.0;
                else if (sx > 1.0) sx = 1.0;
                if (sy < 0.0) sy = 0.0;
                else if (sy > 1.0) sy = 1.0;
            }
            if (!fila_fija) fila_bilin(im, (1.0 - sy) * im->alto - 0.5, &fb);
            bilineal_x(im, &fb, sx * im->ancho - 0.5, src, t->con_alfa ? &a : NULL);
            componer_pixel(t->datos8, t->datosf, t->paso, px, py, src, a);
        }
    }
}

AEstado imagen_dibujar_reducida(const ImagenReducida *im, Lienzo *l, Matriz m, Rect clip) {
    if (!im || !im->rgb || im->ancho < 1 || im->alto < 1) return A_ERR_FORMATO;
    if (!l) return A_ERR_FORMATO;
    int destino_ancho = lienzo_ancho(l);
    int destino_alto = lienzo_alto(l);
    if (destino_ancho < 1 || destino_alto < 1) return A_ERR_FORMATO;
    Matriz inv;
    if (!matriz_inversa(m, &inv)) return A_OK;  // transformación degenerada: nada que dibujar

    Punto esq[4] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    for (int i = 0; i < 4; i++) {
        Punto q = matriz_aplica(m, esq[i]);
        if (i == 0 || q.x < x0) x0 = q.x;
        if (i == 0 || q.x > x1) x1 = q.x;
        if (i == 0 || q.y < y0) y0 = q.y;
        if (i == 0 || q.y > y1) y1 = q.y;
    }
    if (rect_vacio_p(clip)) clip = (Rect){0, 0, destino_ancho, destino_alto};
    Rect recorte = rect_interseca(rect_interseca((Rect){x0, y0, x1, y1}, clip),
                                  (Rect){0, 0, destino_ancho, destino_alto});
    if (rect_vacio_p(recorte)) return A_OK;

    int px0 = (int)floor(recorte.x0), py0 = (int)floor(recorte.y0);
    int px1 = (int)ceil(recorte.x1), py1 = (int)ceil(recorte.y1);
    if (px0 < 0) px0 = 0;
    if (py0 < 0) py0 = 0;
    if (px1 > destino_ancho) px1 = destino_ancho;
    if (py1 > destino_alto) py1 = destino_alto;
    if (px0 >= px1 || py0 >= py1) return A_OK;

    LienzoFormato formato = lienzo_formato(l);
    int paso = lienzo_paso(l);
    uint8_t *datos8 = formato == LIENZO_U8 ? lienzo_datos(l) : NULL;
    float *datosf = formato == LIENZO_F32 ? lienzo_datos_float(l) : NULL;
    if (!datos8 && !datosf) return A_ERR_FORMATO;

    int con_alfa = im->alfa != NULL;

    // Imagen más baja o más estrecha que un píxel: §10.6.5, se pinta entero
    // todo píxel que toca, sin desteñir por cobertura.
    // Camino rápido alineado con los ejes: cobertura fraccional exacta en los
    // bordes, integral de caja 2D exacta al reducir, bilineal Q15 en enteros
    // al ampliar o escalar cerca de 1:1, y reparto por franjas en paralelo.
    if (inv.b == 0.0 && inv.c == 0.0 && m.b == 0.0 && m.c == 0.0 && x1 > x0 && y1 > y0) {
        int rw = px1 - px0;
        int rh = py1 - py0;
        int n_nucleos = hilos_nucleos_entorno(0);
        int usar_par = ((int64_t)rw * (int64_t)rh >= 65536 && rh >= 32 && n_nucleos >= 2);
        int n_franjas = 1;
        int fina_x = (x1 - x0) > 0.0 && (x1 - x0) < 1.0;
        int fina_y = (y1 - y0) > 0.0 && (y1 - y0) < 1.0;
        if (usar_par) {
            n_franjas = n_nucleos * 2;
            if (rh / 16 < n_franjas) n_franjas = rh / 16;
            if (n_franjas > 32) n_franjas = 32;
            if (n_franjas < 2) usar_par = 0;
        }

        if ((double)im->ancho > (x1 - x0) * 1.15 || (double)im->alto > (y1 - y0) * 1.15) {
            BoxSpan *xspans = a_malloc((size_t)rw * sizeof *xspans);
            if (!xspans) return A_ERR_MEMORIA;
            for (int i = 0; i < rw; i++) {
                int px = px0 + i;
                double dx0 = (double)px > x0 ? (double)px : x0;
                double dx1 = (double)(px + 1) < x1 ? (double)(px + 1) : x1;
                double cov_x = dx1 > dx0 ? dx1 - dx0 : 0.0;
                if (cov_x > 1.0) cov_x = 1.0;
                if (fina_x && cov_x > 0.0) cov_x = 1.0;
                double sxa = (inv.a * dx0 + inv.e) * (double)im->ancho;
                double sxb = (inv.a * dx1 + inv.e) * (double)im->ancho;
                xspans[i] = calcula_box_span(sxa, sxb, im->ancho, cov_x);
            }
            TareaBox tb;
            tb.im = im;
            tb.xspans = xspans;
            tb.datos8 = datos8;
            tb.datosf = datosf;
            tb.paso = paso;
            tb.px0 = px0;
            tb.py0 = py0;
            tb.rw = rw;
            tb.rh = rh;
            tb.y0 = y0;
            tb.y1 = y1;
            tb.inv_d = inv.d;
            tb.inv_f = inv.f;
            tb.con_alfa = con_alfa;
            tb.fina_y = fina_y;
            atomic_init(&tb.err_mem, 0);
            if (usar_par) {
                pool_compartido_paralelo(box_franja, &tb, n_franjas);
            } else {
                box_franja(&tb, 0, 1);
            }
            free(xspans);
            return atomic_load_explicit(&tb.err_mem, memory_order_relaxed) ? A_ERR_MEMORIA : A_OK;
        }

        BilinCol *cols = a_malloc((size_t)rw * sizeof *cols);
        if (!cols) return A_ERR_MEMORIA;
        for (int i = 0; i < rw; i++) {
            int px = px0 + i;
            double dx0 = (double)px > x0 ? (double)px : x0;
            double dx1 = (double)(px + 1) < x1 ? (double)(px + 1) : x1;
            double cov_x = dx1 > dx0 ? dx1 - dx0 : 0.0;
            if (cov_x > 1.0) cov_x = 1.0;
            if (fina_x && cov_x > 0.0) cov_x = 1.0;
            uint32_t cx = (uint32_t)(cov_x * 32768.0 + 0.5);
            if (cx > 32768u) cx = 32768u;
            double vx = inv.a * (0.5 * (dx0 + dx1)) + inv.e;
            double sx = vx * (double)im->ancho - 0.5;
            double fxf = floor(sx);
            int ix0 = (int)fxf, ix1 = ix0 + 1;
            uint32_t fx = (uint32_t)((sx - fxf) * 32768.0 + 0.5);
            if (fx > 32768u) fx = 32768u;
            if (ix0 < 0) ix0 = 0;
            if (ix0 >= im->ancho) ix0 = im->ancho - 1;
            if (ix1 < 0) ix1 = 0;
            if (ix1 >= im->ancho) ix1 = im->ancho - 1;
            cols[i].x0 = ix0;
            cols[i].x1 = ix1;
            cols[i].fx = (uint16_t)fx;
            cols[i].cov = (uint16_t)cx;
        }
        TareaBilin tb;
        tb.im = im;
        tb.cols = cols;
        tb.datos8 = datos8;
        tb.datosf = datosf;
        tb.paso = paso;
        tb.px0 = px0;
        tb.py0 = py0;
        tb.rw = rw;
        tb.rh = rh;
        tb.y0 = y0;
        tb.y1 = y1;
        tb.inv_d = inv.d;
        tb.inv_f = inv.f;
        tb.con_alfa = con_alfa;
        tb.fina_y = fina_y;
        if (usar_par) {
            pool_compartido_paralelo(bilin_franja, &tb, n_franjas);
        } else {
            bilin_franja(&tb, 0, 1);
        }
        free(cols);
        return A_OK;
    }

    {
        int fina = ((x1 - x0) > 0.0 && (x1 - x0) < 1.0) || ((y1 - y0) > 0.0 && (y1 - y0) < 1.0);
        int rh = py1 - py0;
        int n_nucleos = hilos_nucleos_entorno(0);
        int usar_par = ((int64_t)(px1 - px0) * (int64_t)rh >= 65536 && rh >= 32 && n_nucleos >= 2);
        int n_franjas = 1;
        TareaGen tg;
        if (usar_par) {
            n_franjas = n_nucleos * 2;
            if (rh / 16 < n_franjas) n_franjas = rh / 16;
            if (n_franjas > 32) n_franjas = 32;
            if (n_franjas < 2) usar_par = 0;
        }
        tg.im = im;
        tg.datos8 = datos8;
        tg.datosf = datosf;
        tg.paso = paso;
        tg.px0 = px0;
        tg.py0 = py0;
        tg.px1 = px1;
        tg.py1 = py1;
        tg.inv = inv;
        tg.con_alfa = con_alfa;
        tg.fina = fina;
        if (usar_par) pool_compartido_paralelo(gen_franja, &tg, n_franjas);
        else gen_franja(&tg, 0, 1);
    }
    return A_OK;
}

#define IMAGEN_MAX_REDUCIDA 4096

// El puente no tiene destructor: los búferes que entrega pdf_stream (f->datos y
// el de cada /SMask o /Mask de imagen) son de quien llama (ver
// puente_imagen.c). Las máscaras viven en ranuras del hilo que se pisan en la
// siguiente llamada, así que se liberan aquí mismo, al terminar de dibujar.
static void fuente_liberar(FuenteImagen *f) {
    for (const FuenteImagen *s = f; s; s = s->smask) {
        free((void *)s->datos);
        if (s->color_liberar_fn) s->color_liberar_fn(s->color_ctx);
    }
    for (const FuenteImagen *s = f->mascara_dura; s; s = s->smask) {
        free((void *)s->datos);
        if (s->color_liberar_fn) s->color_liberar_fn(s->color_ctx);
    }
    f->datos = NULL;
    f->smask = NULL;
    f->mascara_dura = NULL;
    f->clave_color = NULL;
    f->n_clave_color = 0;
    f->color_convertir_fn = NULL;
    f->color_liberar_fn = NULL;
    f->color_ctx = NULL;
}

AEstado imagen_dibujar_color_def(PdfDoc *d, const PdfObj *obj, Lienzo *l, Matriz m, Rect clip,
                                 Color relleno, const PdfObj *const def_cs[3]) {
    FuenteImagen f;
    memset(&f, 0, sizeof f);
    AEstado e = pdf_imagen_fuente_def(d, obj, &f, def_cs);
    if (e != A_OK) {
        fuente_liberar(&f);
        return e;
    }
    if (f.mascara) f.relleno = relleno;

    Punto esq[4] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    for (int i = 0; i < 4; i++) {
        Punto q = matriz_aplica(m, esq[i]);
        if (i == 0 || q.x < x0) x0 = q.x;
        if (i == 0 || q.x > x1) x1 = q.x;
        if (i == 0 || q.y < y0) y0 = q.y;
        if (i == 0 || q.y > y1) y1 = q.y;
    }
    int ancho = 1, alto = 1;
    double w = x1 - x0, h = y1 - y0;
    if (w >= IMAGEN_MAX_REDUCIDA) ancho = IMAGEN_MAX_REDUCIDA;
    else if (w > 0) ancho = (int)ceil(w) + 1;
    if (ancho < 1) ancho = 1;
    if (h >= IMAGEN_MAX_REDUCIDA) alto = IMAGEN_MAX_REDUCIDA;
    else if (h > 0) alto = (int)ceil(h) + 1;
    if (alto < 1) alto = 1;

    ImagenReducida im;
    e = imagen_decodificar(&f, ancho, alto, &im);
    if (e == A_OK) {
        e = imagen_dibujar_reducida(&im, l, m, clip);
        imagen_reducida_liberar(&im);
    }
    fuente_liberar(&f);
    return e;
}

AEstado imagen_dibujar_color(PdfDoc *d, const PdfObj *obj, Lienzo *l, Matriz m, Rect clip,
                             Color relleno) {
    return imagen_dibujar_color_def(d, obj, l, m, clip, relleno, NULL);
}

AEstado imagen_dibujar(PdfDoc *d, const PdfObj *obj, Lienzo *l, Matriz m, Rect clip) {
    return imagen_dibujar_color(d, obj, l, m, clip, (Color){0.f, 0.f, 0.f, 1.f});
}
