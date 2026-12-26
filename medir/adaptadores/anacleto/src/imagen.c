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

#include "imagen.h"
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
        double k = c[3];
        rgb[0] = canal((1.0 - c[0]) * (1.0 - k));
        rgb[1] = canal((1.0 - c[1]) * (1.0 - k));
        rgb[2] = canal((1.0 - c[2]) * (1.0 - k));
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

#define IM_MAX_COMP 8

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

// Convierte una fila de muestras empaquetadas a RGB y, si hace falta, alfa.
// paleta_rgb son las entradas de Indexed ya convertidas.
static void fila_a_rgb(const FuenteImagen *f, const uint8_t *fila, int64_t ancho,
                       uint8_t *rgb, uint8_t *alfa, int como_alfa,
                       const uint8_t (*paleta_rgb)[3]) {
    // Ruta rápida: muestras RGB de 8 bits que ya son el color final.
    if (rgb && !f->mascara && !f->indexed && f->bpc == 8 && f->componentes == 3 &&
        f->espacio == IM_ESPACIO_RGB && decodifica_identidad(f) && !f->clave_color &&
        !f->color_convertir_fn) {
        memcpy(rgb, fila, (size_t)ancho * 3);
        if (alfa) memset(alfa, 255, (size_t)ancho);
        return;
    }
    int n = f->componentes;
    if (n < 1) n = 1;
    if (n > IM_MAX_COMP) n = IM_MAX_COMP;
    // Con 8 bits por componente, decodificar() sale de una tabla de 256 y el
    // switch de muestra_bits desaparece del bucle.
    double lut[IM_MAX_COMP][256] = {{0.0}};
    int con_lut = f->bpc == 8 && !f->mascara && !f->indexed;
    if (con_lut)
        for (int k = 0; k < n; k++)
            for (int v = 0; v < 256; v++) lut[k][v] = decodificar(f, k, (unsigned)v, 8);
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
                              uint8_t *alfa, int como_alfa) {
    int ident = decodifica_identidad(f);
    if (ident && !f->clave_color && !como_alfa && !f->color_convertir_fn) {
        if (alfa) memset(alfa, 255, (size_t)ancho);
        return;
    }
    int nc = f->componentes;
    if (nc < 1) nc = 1;
    if (nc > 4) nc = 4;
    for (int64_t x = 0; x < ancho; x++) {
        uint8_t *p = fila + x * 3;
        unsigned crudo[4] = {p[0], p[1], p[2], 0};
        int nclave = nc == 1 ? 1 : (nc == 3 ? 3 : 0);
        int apagado = nclave ? clave_apaga(f, crudo, nclave) : 0;
        double c0 = p[0] / 255.0, c1 = p[1] / 255.0, c2 = p[2] / 255.0;
        if (!ident && f->decodifica) {
            if (nc == 1) {
                c0 = c1 = c2 = decodificar(f, 0, p[0], 8);
            } else if (nc == 3 && f->n_decodifica >= 6) {
                c0 = decodificar(f, 0, p[0], 8);
                c1 = decodificar(f, 1, p[1], 8);
                c2 = decodificar(f, 2, p[2], 8);
            }
        }
        if (como_alfa) {
            uint8_t v = canal(c0);
            p[0] = p[1] = p[2] = v;
            if (alfa) alfa[x] = apagado ? 0 : v;
        } else if (f->color_convertir_fn && (nc == 1 || nc == 3)) {
            float cf[3] = {(float)c0, (float)c1, (float)c2};
            f->color_convertir_fn(f->color_ctx, cf, nc, p);
            if (alfa) alfa[x] = apagado ? 0 : 255;
        } else {
            p[0] = canal(c0);
            p[1] = canal(c1);
            p[2] = canal(c2);
            if (alfa) alfa[x] = apagado ? 0 : 255;
        }
    }
}

static AEstado reducir_dct(const FuenteImagen *f, int64_t ancho_dst, int64_t alto_dst,
                           uint8_t *rgb, uint8_t *alfa, int como_alfa, CuentaImagen *cuenta) {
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
    int comun = !cmyk_crudo && decodifica_identidad(f) && !f->clave_color && !como_alfa &&
                !f->color_convertir_fn;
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
            fila_a_rgb(&fc, fila_cmyk, jw, fila, fila_alfa, como_alfa, NULL);
        } else {
            if (jpeg_filas(j, y, y + 1, fila) != 1) {
                res = A_ERR_FORMATO;
                break;
            }
            if (!comun) jpeg_ajustar_fila(f, fila, jw, fila_alfa, como_alfa);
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
static AEstado reducir_fuente(const FuenteImagen *f, int64_t ancho_dst, int64_t alto_dst,
                              uint8_t *rgb, uint8_t *alfa, int como_alfa, CuentaImagen *cuenta) {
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
        return reducir_dct(f, ancho_dst, alto_dst, rgb, alfa, como_alfa, cuenta);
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
    // Formato común (RGB de 8 bits, sin máscara, índice, /Decode efectivo ni
    // clave de color): las muestras se suman tal cual, sin materializar una
    // fila RGB intermedia.
    int comun = !f->mascara && !f->indexed && f->bpc == 8 && decodifica_identidad(f) &&
                f->componentes == 3 && f->espacio == IM_ESPACIO_RGB && !f->clave_color &&
                !f->color_convertir_fn;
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
    uint8_t paleta_rgb[256][3];
    if ((!comun && (!fila_rgb || (con_alfa && !fila_alfa))) || !acc || !ncelda || !x0 || !x1)
        goto fin;

    for (int64_t tx = 0; tx < ancho_dst; tx++) {
        x0[tx] = tx * f->ancho / ancho_dst;
        x1[tx] = (tx + 1) * f->ancho / ancho_dst;
        if (x1[tx] <= x0[tx]) x1[tx] = x0[tx] + 1;
    }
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

    res = A_OK;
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
        fila_a_rgb(f, lf.fila, f->ancho, fila_rgb, fila_alfa, como_alfa, paleta_rgb);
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
    if (f->mascara || f->clave_color) {
        size_t bpix = (size_t)bw * (size_t)bh;
        if (bw == ow && bh == oh) {
            uint8_t *propia = a_malloc(npix);
            if (!propia) {
                e = A_ERR_MEMORIA;
                goto fin;
            }
            e = reducir_fuente(f, ow, oh, rgb, propia, 0, &c);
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
            e = reducir_fuente(f, bw, bh, brgb, balfa, 0, &c);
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
        e = reducir_fuente(f, ow, oh, rgb, NULL, 0, &c);
        if (e != A_OK) goto fin;
    } else {
        uint8_t *brgb = a_malloc((size_t)bw * (size_t)bh * 3);
        if (!brgb) {
            e = A_ERR_MEMORIA;
            goto fin;
        }
        e = reducir_fuente(f, bw, bh, brgb, NULL, 0, &c);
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

    LienzoFormato formato = lienzo_formato(l);
    int paso = lienzo_paso(l);
    uint8_t *datos8 = formato == LIENZO_U8 ? lienzo_datos(l) : NULL;
    float *datosf = formato == LIENZO_F32 ? lienzo_datos_float(l) : NULL;
    if (!datos8 && !datosf) return A_ERR_FORMATO;

    int con_alfa = im->alfa != NULL;
    int fila_fija = inv.b == 0.0;  // sin giro: la parte y es constante por fila
    for (int py = py0; py < py1; py++) {
        double vx = inv.a * (px0 + 0.5) + inv.c * (py + 0.5) + inv.e;
        double vy = inv.b * (px0 + 0.5) + inv.d * (py + 0.5) + inv.f;
        if (fila_fija && (vy < 0.0 || vy > 1.0)) continue;
        FilaBilin fb = {0, 0, 0.0, 0.0};
        if (fila_fija) fila_bilin(im, (1.0 - vy) * im->alto - 0.5, &fb);
        for (int px = px0; px < px1; px++, vx += inv.a, vy += inv.b) {
            // Recorte fuera del píxel antes de muestrear.
            if (vx < 0.0 || vx > 1.0 || vy < 0.0 || vy > 1.0) continue;
            if (!fila_fija) fila_bilin(im, (1.0 - vy) * im->alto - 0.5, &fb);
            uint8_t src[3];
            int a = 255;
            bilineal_x(im, &fb, vx * im->ancho - 0.5, src, con_alfa ? &a : NULL);
            componer_pixel(datos8, datosf, paso, px, py, src, a);
        }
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

AEstado imagen_dibujar_color(PdfDoc *d, const PdfObj *obj, Lienzo *l, Matriz m, Rect clip,
                             Color relleno) {
    FuenteImagen f;
    memset(&f, 0, sizeof f);
    AEstado e = pdf_imagen_fuente(d, obj, &f);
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
    if (h >= IMAGEN_MAX_REDUCIDA) alto = IMAGEN_MAX_REDUCIDA;
    else if (h > 0) alto = (int)ceil(h) + 1;

    ImagenReducida im;
    e = imagen_decodificar(&f, ancho, alto, &im);
    if (e == A_OK) {
        e = imagen_dibujar_reducida(&im, l, m, clip);
        imagen_reducida_liberar(&im);
    }
    fuente_liberar(&f);
    return e;
}

AEstado imagen_dibujar(PdfDoc *d, const PdfObj *obj, Lienzo *l, Matriz m, Rect clip) {
    return imagen_dibujar_color(d, obj, l, m, clip, (Color){0.f, 0.f, 0.f, 1.f});
}
