// Pruebas del módulo de imágenes de Anacleto.
//
// Imágenes pequeñas construidas a mano (sin PDFs ni herramientas externas):
// espacios de color, bpc, /Decode, Indexed, /ImageMask, /SMask, predictores,
// filtros (ASCIIHex, ASCII85, RunLength, LZW y Flate), reducción por cajas de
// 46x46 (la proporción del gigapixel), contadores de 64 bits y dibujo
// bilineal con recorte. Devuelve 0 si todo pasa.

#include "imagen.h"

#include <stdio.h>

static int fallos;
static int comprobaciones;

#define COMPROBAR(cond)                                                        \
    do {                                                                       \
        comprobaciones++;                                                      \
        if (!(cond)) {                                                         \
            fallos++;                                                          \
            fprintf(stderr, "FALLO %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                      \
    } while (0)

#define COMPROBAR_IGUAL(a, b)                                                         \
    do {                                                                              \
        comprobaciones++;                                                             \
        long long va = (long long)(a), vb = (long long)(b);                            \
        if (va != vb) {                                                               \
            fallos++;                                                                 \
            fprintf(stderr, "FALLO %s:%d: %s = %lld, se esperaba %lld\n", __FILE__,    \
                    __LINE__, #a, va, vb);                                             \
        }                                                                             \
    } while (0)

// ------------------------------------------------------------------ utilidades

static FuenteImagen fuente(int64_t ancho, int64_t alto, int bpc, ImEspacio espacio,
                           int componentes, const uint8_t *datos, size_t n) {
    FuenteImagen f;
    memset(&f, 0, sizeof f);
    f.ancho = ancho;
    f.alto = alto;
    f.bpc = bpc;
    f.espacio = espacio;
    f.componentes = componentes;
    f.datos = datos;
    f.n_datos = n;
    f.filtros[0] = IM_FILTRO_CRUDO;
    f.n_filtros = 1;
    f.predictor = 1;
    return f;
}

// Puente falso con el analizador: el objeto de prueba es una FuenteImagen.
// imagen_dibujar libera lo que entrega el puente (los datos y los de la cadena
// /SMask o /Mask de imagen), así que se copian al montón como haría pdf_stream;
// las estructuras de las máscaras son ranuras estáticas, como las del puente
// real.
static FuenteImagen puente_smask_falso;
static FuenteImagen puente_mascara_falso;

static uint8_t *copiar_datos(const uint8_t *p, size_t n) {
    if (!p) return NULL;
    uint8_t *c = a_malloc(n);
    if (c) memcpy(c, p, n);
    return c;
}

AEstado pdf_imagen_fuente(PdfDoc *d, const PdfObj *obj, FuenteImagen *f) {
    (void)d;
    *f = *(const FuenteImagen *)obj;
    f->datos = copiar_datos(f->datos, f->n_datos);
    if (!f->datos && f->n_datos) return A_ERR_MEMORIA;
    if (f->smask) {
        puente_smask_falso = *f->smask;
        FuenteImagen *s = &puente_smask_falso;
        s->datos = copiar_datos(s->datos, s->n_datos);
        if (!s->datos && s->n_datos) {
            free((void *)f->datos);
            f->datos = NULL;
            f->smask = NULL;
            return A_ERR_MEMORIA;
        }
        s->smask = NULL;  // las pruebas no anidan más
        s->mascara_dura = NULL;
        f->smask = s;
    }
    if (f->mascara_dura) {
        puente_mascara_falso = *f->mascara_dura;
        FuenteImagen *s = &puente_mascara_falso;
        s->datos = copiar_datos(s->datos, s->n_datos);
        if (!s->datos && s->n_datos) {
            free((void *)f->datos);
            f->datos = NULL;
            f->mascara_dura = NULL;
            return A_ERR_MEMORIA;
        }
        s->smask = NULL;
        s->mascara_dura = NULL;
        f->mascara_dura = s;
    }
    return A_OK;
}

static uint32_t adler32_de(const uint8_t *p, size_t n) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; i++) {
        a = (a + p[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

// Flujo zlib con bloques almacenados (sin compresión).
static size_t zlib_almacenado(const uint8_t *texto, size_t n, uint8_t *salida) {
    size_t k = 0;
    salida[k++] = 0x78;
    salida[k++] = 0x01;
    size_t resto = n;
    const uint8_t *p = texto;
    do {
        size_t trozo = resto > 65535 ? 65535 : resto;
        int ultimo = trozo == resto;
        salida[k++] = (uint8_t)(ultimo ? 1 : 0);
        salida[k++] = (uint8_t)(trozo & 0xff);
        salida[k++] = (uint8_t)(trozo >> 8);
        uint16_t nl = (uint16_t)~(uint16_t)trozo;
        salida[k++] = (uint8_t)(nl & 0xff);
        salida[k++] = (uint8_t)(nl >> 8);
        memcpy(salida + k, p, trozo);
        k += trozo;
        p += trozo;
        resto -= trozo;
    } while (resto > 0);
    uint32_t adler = adler32_de(texto, n);
    salida[k++] = (uint8_t)(adler >> 24);
    salida[k++] = (uint8_t)(adler >> 16);
    salida[k++] = (uint8_t)(adler >> 8);
    salida[k++] = (uint8_t)adler;
    return k;
}

typedef struct {
    uint8_t *p;
    size_t n;
    uint32_t acc;
    int nbits;
} EscritorBits;

// Añade los 'bits' menos significativos de 'valor', del menos al más
// significativo (el orden en que deflate los espera).
static void eb_poner(EscritorBits *e, uint32_t valor, int bits) {
    for (int i = 0; i < bits; i++) {
        if ((valor >> i) & 1u) e->acc |= 1u << e->nbits;
        e->nbits++;
        if (e->nbits == 8) {
            e->p[e->n++] = (uint8_t)e->acc;
            e->acc = 0;
            e->nbits = 0;
        }
    }
}

// Escribe un código Huffman: los códigos van del bit más significativo al menos.
static void eb_codigo(EscritorBits *e, uint32_t codigo, int bits) {
    for (int i = bits - 1; i >= 0; i--) eb_poner(e, (codigo >> i) & 1u, 1);
}

// Flujo zlib con un único bloque de Huffman fijo (RFC 1951).
static size_t zlib_fijo(const uint8_t *texto, size_t n, uint8_t *salida) {
    size_t k = 0;
    salida[k++] = 0x78;
    salida[k++] = 0x01;
    EscritorBits e = {salida + k, 0, 0, 0};
    eb_poner(&e, 1, 1);  // BFINAL
    eb_poner(&e, 1, 2);  // BTYPE = 01 (fijo)
    for (size_t i = 0; i < n; i++) {
        uint32_t c = texto[i];
        if (c <= 143) eb_codigo(&e, 0x30u + c, 8);
        else eb_codigo(&e, 0x190u + (c - 144), 9);
    }
    eb_codigo(&e, 0, 7);  // fin de bloque (símbolo 256)
    if (e.nbits) e.p[e.n++] = (uint8_t)e.acc;
    k += e.n;
    uint32_t adler = adler32_de(texto, n);
    salida[k++] = (uint8_t)(adler >> 24);
    salida[k++] = (uint8_t)(adler >> 16);
    salida[k++] = (uint8_t)(adler >> 8);
    salida[k++] = (uint8_t)adler;
    return k;
}

// ------------------------------------------------------------------ lienzo falso
//
// Cada prueba se enlaza sola con su módulo, así que el rasterizador no está:
// se imitan las funciones que usa el dibujo, con la misma semántica (RGBA
// premultiplicado, paso en bytes). `struct Lienzo` ya lo define raster.h.

static Lienzo *crear_lienzo(int ancho, int alto, LienzoFormato formato) {
    if (ancho <= 0 || alto <= 0) return NULL;
    Lienzo *l = a_calloc(1, sizeof *l);
    if (!l) return NULL;
    l->ancho = ancho;
    l->alto = alto;
    l->formato = formato;
    l->paso = ancho * (formato == LIENZO_U8 ? 4 : 16);
    l->datos = a_calloc((size_t)l->paso, (size_t)alto);
    if (!l->datos) {
        free(l);
        return NULL;
    }
    return l;
}

Lienzo *lienzo_nuevo(int ancho, int alto) { return crear_lienzo(ancho, alto, LIENZO_U8); }

Lienzo *lienzo_nuevo_float(int ancho, int alto) { return crear_lienzo(ancho, alto, LIENZO_F32); }

void lienzo_libre(Lienzo *l) {
    if (!l) return;
    free(l->datos);
    free(l);
}

void lienzo_borrar(Lienzo *l) {
    if (l) memset(l->datos, 0, (size_t)l->paso * (size_t)l->alto);
}

int lienzo_ancho(const Lienzo *l) { return l ? l->ancho : 0; }
int lienzo_alto(const Lienzo *l) { return l ? l->alto : 0; }
int lienzo_paso(const Lienzo *l) { return l ? l->paso : 0; }
LienzoFormato lienzo_formato(const Lienzo *l) { return l ? l->formato : LIENZO_U8; }
uint8_t *lienzo_datos(Lienzo *l) { return l ? (uint8_t *)l->datos : NULL; }
float *lienzo_datos_float(Lienzo *l) { return l ? (float *)l->datos : NULL; }

// Igual que el rasterizador: compone sobre blanco.
void lienzo_a_rgb(const Lienzo *l, uint8_t *destino) {
    if (!l || !destino) return;
    for (int y = 0; y < l->alto; y++) {
        if (l->formato == LIENZO_U8) {
            const uint8_t *f = (const uint8_t *)l->datos + (size_t)y * (size_t)l->paso;
            for (int x = 0; x < l->ancho; x++) {
                int a = f[4 * x + 3];
                int r = f[4 * x] + 255 - a;
                int g = f[4 * x + 1] + 255 - a;
                int b = f[4 * x + 2] + 255 - a;
                destino[0] = (uint8_t)(r > 255 ? 255 : r);
                destino[1] = (uint8_t)(g > 255 ? 255 : g);
                destino[2] = (uint8_t)(b > 255 ? 255 : b);
                destino += 3;
            }
        } else {
            const float *f = (const float *)l->datos + (size_t)y * (size_t)(l->paso / 4);
            for (int x = 0; x < l->ancho; x++) {
                float a = f[4 * x + 3];
                float r = (f[4 * x] + 1.0f - a) * 255.0f;
                float g = (f[4 * x + 1] + 1.0f - a) * 255.0f;
                float b = (f[4 * x + 2] + 1.0f - a) * 255.0f;
                if (r < 0) r = 0;
                if (r > 255) r = 255;
                if (g < 0) g = 0;
                if (g > 255) g = 255;
                if (b < 0) b = 0;
                if (b > 255) b = 255;
                destino[0] = (uint8_t)(r + 0.5f);
                destino[1] = (uint8_t)(g + 0.5f);
                destino[2] = (uint8_t)(b + 0.5f);
                destino += 3;
            }
        }
    }
}

// ------------------------------------------------------------------ pruebas

static void prueba_gris(void) {
    static const uint8_t datos[4] = {0, 85, 170, 255};
    FuenteImagen f = fuente(2, 2, 8, IM_ESPACIO_GRAY, 1, datos, sizeof datos);
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 2, 2, &im) == A_OK);
    COMPROBAR_IGUAL(im.ancho, 2);
    COMPROBAR_IGUAL(im.alto, 2);
    if (im.rgb) {
        for (int i = 0; i < 4; i++) {
            COMPROBAR_IGUAL(im.rgb[i * 3], datos[i]);
            COMPROBAR_IGUAL(im.rgb[i * 3 + 1], datos[i]);
            COMPROBAR_IGUAL(im.rgb[i * 3 + 2], datos[i]);
        }
    }
    COMPROBAR(im.alfa == NULL);
    imagen_reducida_liberar(&im);

    // Pedir más que la fuente se queda en el tamaño de la fuente.
    COMPROBAR(imagen_decodificar(&f, 10, 10, &im) == A_OK);
    COMPROBAR_IGUAL(im.ancho, 2);
    COMPROBAR_IGUAL(im.alto, 2);
    imagen_reducida_liberar(&im);
}

static void prueba_bpc(void) {
    ImagenReducida im;
    // 1 bit: 10101010
    static const uint8_t uno[1] = {0xAA};
    FuenteImagen f = fuente(8, 1, 1, IM_ESPACIO_GRAY, 1, uno, 1);
    COMPROBAR(imagen_decodificar(&f, 8, 1, &im) == A_OK);
    if (im.rgb)
        for (int i = 0; i < 8; i++) COMPROBAR_IGUAL(im.rgb[i * 3], (i & 1) ? 0 : 255);
    imagen_reducida_liberar(&im);

    // 2 bits: 00 01 10 11 -> 0, 85, 170, 255
    static const uint8_t dos[1] = {0x1B};
    f = fuente(4, 1, 2, IM_ESPACIO_GRAY, 1, dos, 1);
    COMPROBAR(imagen_decodificar(&f, 4, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 0);
        COMPROBAR_IGUAL(im.rgb[3], 85);
        COMPROBAR_IGUAL(im.rgb[6], 170);
        COMPROBAR_IGUAL(im.rgb[9], 255);
    }
    imagen_reducida_liberar(&im);

    // 4 bits: 0 1 2 3 -> 0, 17, 34, 51
    static const uint8_t cuatro[2] = {0x01, 0x23};
    f = fuente(4, 1, 4, IM_ESPACIO_GRAY, 1, cuatro, 2);
    COMPROBAR(imagen_decodificar(&f, 4, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 0);
        COMPROBAR_IGUAL(im.rgb[3], 17);
        COMPROBAR_IGUAL(im.rgb[6], 34);
        COMPROBAR_IGUAL(im.rgb[9], 51);
    }
    imagen_reducida_liberar(&im);
}

static void prueba_rgb(void) {
    static const uint8_t datos[6] = {255, 0, 0, 0, 255, 0};
    FuenteImagen f = fuente(2, 1, 8, IM_ESPACIO_RGB, 3, datos, sizeof datos);
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 255);
        COMPROBAR_IGUAL(im.rgb[1], 0);
        COMPROBAR_IGUAL(im.rgb[2], 0);
        COMPROBAR_IGUAL(im.rgb[3], 0);
        COMPROBAR_IGUAL(im.rgb[4], 255);
        COMPROBAR_IGUAL(im.rgb[5], 0);
    }
    imagen_reducida_liberar(&im);
}

static void prueba_cmyk(void) {
    static const uint8_t blanco[4] = {0, 0, 0, 0};
    static const uint8_t negro[4] = {0, 0, 0, 255};
    static const uint8_t rojo[4] = {0, 255, 255, 0};
    ImagenReducida im;

    FuenteImagen f = fuente(1, 1, 8, IM_ESPACIO_CMYK, 4, blanco, 4);
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 255);
        COMPROBAR_IGUAL(im.rgb[1], 255);
        COMPROBAR_IGUAL(im.rgb[2], 255);
    }
    imagen_reducida_liberar(&im);

    f = fuente(1, 1, 8, IM_ESPACIO_CMYK, 4, negro, 4);
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 0);
        COMPROBAR_IGUAL(im.rgb[1], 0);
        COMPROBAR_IGUAL(im.rgb[2], 0);
    }
    imagen_reducida_liberar(&im);

    f = fuente(1, 1, 8, IM_ESPACIO_CMYK, 4, rojo, 4);
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 255);
        COMPROBAR_IGUAL(im.rgb[1], 0);
        COMPROBAR_IGUAL(im.rgb[2], 0);
    }
    imagen_reducida_liberar(&im);
}

static void prueba_decode(void) {
    static const uint8_t datos[2] = {0, 255};
    static const double invertir[2] = {1.0, 0.0};
    FuenteImagen f = fuente(2, 1, 8, IM_ESPACIO_GRAY, 1, datos, 2);
    f.decodifica = invertir;
    f.n_decodifica = 2;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 255);
        COMPROBAR_IGUAL(im.rgb[3], 0);
    }
    imagen_reducida_liberar(&im);

    // RGB con /Decode identidad: las muestras valen igual (ruta rápida).
    static const uint8_t rgb3[3] = {10, 20, 30};
    static const double identidad[6] = {0.0, 1.0, 0.0, 1.0, 0.0, 1.0};
    f = fuente(1, 1, 8, IM_ESPACIO_RGB, 3, rgb3, 3);
    f.decodifica = identidad;
    f.n_decodifica = 6;
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 10);
        COMPROBAR_IGUAL(im.rgb[1], 20);
        COMPROBAR_IGUAL(im.rgb[2], 30);
    }
    imagen_reducida_liberar(&im);

    // Y con un /Decode no identidad: la LUT de 8 bits invierte cada canal.
    static const double inverso_rgb[6] = {1.0, 0.0, 1.0, 0.0, 1.0, 0.0};
    f.decodifica = inverso_rgb;
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 245);
        COMPROBAR_IGUAL(im.rgb[1], 235);
        COMPROBAR_IGUAL(im.rgb[2], 225);
    }
    imagen_reducida_liberar(&im);
}

static void prueba_indexed(void) {
    static const uint8_t datos[2] = {1, 0};
    static const uint8_t paleta[6] = {255, 0, 0, 0, 255, 0};  // rojo, verde
    FuenteImagen f = fuente(2, 1, 8, IM_ESPACIO_RGB, 1, datos, 2);
    f.indexed = 1;
    f.n_entradas = 2;
    f.paleta = paleta;
    f.n_paleta = sizeof paleta;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 0);
        COMPROBAR_IGUAL(im.rgb[1], 255);
        COMPROBAR_IGUAL(im.rgb[2], 0);
        COMPROBAR_IGUAL(im.rgb[3], 255);
        COMPROBAR_IGUAL(im.rgb[4], 0);
        COMPROBAR_IGUAL(im.rgb[5], 0);
    }
    imagen_reducida_liberar(&im);
}

static void prueba_mascara(void) {
    static const uint8_t datos[1] = {0x80};  // ISO: muestra 1 no pinta, muestra 0 sí
    FuenteImagen f = fuente(2, 1, 1, IM_ESPACIO_GRAY, 1, datos, 1);
    f.mascara = 1;
    f.relleno = (Color){1.0f, 0.0f, 0.0f, 1.0f};
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    if (im.rgb && im.alfa) {
        COMPROBAR_IGUAL(im.rgb[3], 255);
        COMPROBAR_IGUAL(im.rgb[4], 0);
        COMPROBAR_IGUAL(im.alfa[0], 0);
        COMPROBAR_IGUAL(im.alfa[1], 255);
    } else {
        COMPROBAR(im.rgb != NULL);
        COMPROBAR(im.alfa != NULL);
    }
    imagen_reducida_liberar(&im);

    // Opacidad del relleno (/ca): viene premultiplicada en el alfa del color;
    // el color se des-premultiplica y el alfa del esténcil es su alfa.
    f.relleno = (Color){0.5f, 0.0f, 0.0f, 0.5f};
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    if (im.rgb && im.alfa) {
        COMPROBAR_IGUAL(im.rgb[3], 255);  // 0,5 / 0,5: rojo pleno
        COMPROBAR_IGUAL(im.rgb[4], 0);
        COMPROBAR_IGUAL(im.alfa[0], 0);
        COMPROBAR_IGUAL(im.alfa[1], 128);  // 0,5 * 255 = 127,5
    }
    imagen_reducida_liberar(&im);
}

static void prueba_smask(void) {
    static const uint8_t rgb[3] = {255, 255, 255};
    static const uint8_t gris[1] = {128};
    FuenteImagen mascara = fuente(1, 1, 8, IM_ESPACIO_GRAY, 1, gris, 1);
    FuenteImagen f = fuente(1, 1, 8, IM_ESPACIO_RGB, 3, rgb, 3);
    f.smask = &mascara;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.alfa) COMPROBAR_IGUAL(im.alfa[0], 128);
    else COMPROBAR(im.alfa != NULL);
    imagen_reducida_liberar(&im);
}

// /Mask como array de clave de color: apaga las muestras que caen en todos los
// rangos, sin tocar el color.
static void prueba_mask_clave(void) {
    static const uint8_t datos[6] = {255, 0, 0, 0, 255, 0};  // rojo, verde
    static const double clave[6] = {255, 255, 0, 0, 0, 0};   // rojo puro
    FuenteImagen f = fuente(2, 1, 8, IM_ESPACIO_RGB, 3, datos, sizeof datos);
    f.clave_color = clave;
    f.n_clave_color = 6;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    if (im.rgb && im.alfa) {
        COMPROBAR_IGUAL(im.alfa[0], 0);
        COMPROBAR_IGUAL(im.alfa[1], 255);
        COMPROBAR_IGUAL(im.rgb[3], 0);    // el píxel visible no se toca
        COMPROBAR_IGUAL(im.rgb[4], 255);
        COMPROBAR_IGUAL(im.rgb[5], 0);
    } else {
        COMPROBAR(im.rgb != NULL);
        COMPROBAR(im.alfa != NULL);
    }
    imagen_reducida_liberar(&im);

    // Reducida a un píxel: el alfa es la fracción visible (1 de 2) y el color,
    // la media premultiplicada (solo cuenta el píxel visible).
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.rgb && im.alfa) {
        COMPROBAR_IGUAL(im.alfa[0], 128);
        COMPROBAR_IGUAL(im.rgb[0], 0);
        COMPROBAR_IGUAL(im.rgb[1], 255);
        COMPROBAR_IGUAL(im.rgb[2], 0);
    }
    imagen_reducida_liberar(&im);

    // Un componente fuera de su rango ya no apaga.
    static const uint8_t azul[3] = {255, 0, 200};
    static const double rango[6] = {200, 255, 0, 100, 0, 10};
    f = fuente(1, 1, 8, IM_ESPACIO_RGB, 3, azul, sizeof azul);
    f.clave_color = rango;
    f.n_clave_color = 6;
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.alfa) COMPROBAR_IGUAL(im.alfa[0], 255);
    else COMPROBAR(im.alfa != NULL);
    imagen_reducida_liberar(&im);

    // También con muestras empaquetadas: gris de 4 bits, 0 y 15, clave [0 0].
    static const uint8_t gris4[1] = {0x0F};
    static const double clave4[2] = {0, 0};
    f = fuente(2, 1, 4, IM_ESPACIO_GRAY, 1, gris4, 1);
    f.clave_color = clave4;
    f.n_clave_color = 2;
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    if (im.rgb && im.alfa) {
        COMPROBAR_IGUAL(im.alfa[0], 0);
        COMPROBAR_IGUAL(im.alfa[1], 255);
        COMPROBAR_IGUAL(im.rgb[3], 255);
    } else {
        COMPROBAR(im.rgb != NULL);
        COMPROBAR(im.alfa != NULL);
    }
    imagen_reducida_liberar(&im);
}

// /Mask como imagen de 1 bit (/ImageMask implícita, ISO 32000 §8.9.6.4):
// la muestra 0 pinta y la 1 oculta, respetando /Decode.
static void prueba_mask_imagen(void) {
    static const uint8_t blanco[12] = {
        255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    };
    static const uint8_t bits[2] = {0x40, 0x40};  // 2x2: 01 / 01 (0=visible, 1=oculta)
    FuenteImagen dura = fuente(2, 2, 1, IM_ESPACIO_GRAY, 1, bits, sizeof bits);
    dura.mascara = 1;  // el puente la rellena como /ImageMask
    FuenteImagen f = fuente(2, 2, 8, IM_ESPACIO_RGB, 3, blanco, sizeof blanco);
    f.mascara_dura = &dura;
    ImagenReducida im;

    COMPROBAR(imagen_decodificar(&f, 2, 2, &im) == A_OK);
    if (im.alfa) {
        COMPROBAR_IGUAL(im.alfa[0], 255);
        COMPROBAR_IGUAL(im.alfa[1], 0);
        COMPROBAR_IGUAL(im.alfa[2], 255);
        COMPROBAR_IGUAL(im.alfa[3], 0);
    } else {
        COMPROBAR(im.alfa != NULL);
    }
    imagen_reducida_liberar(&im);

    // Reducida: la máscara se promedia con las mismas cajas (2 visibles de 4).
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.alfa) COMPROBAR_IGUAL(im.alfa[0], 128);
    else COMPROBAR(im.alfa != NULL);
    imagen_reducida_liberar(&im);

    // /Decode [1 0]: invierte qué muestras son visibles.
    static const double invierte[2] = {1.0, 0.0};
    dura.decodifica = invierte;
    dura.n_decodifica = 2;
    COMPROBAR(imagen_decodificar(&f, 2, 2, &im) == A_OK);
    if (im.alfa) {
        COMPROBAR_IGUAL(im.alfa[0], 0);
        COMPROBAR_IGUAL(im.alfa[1], 255);
        COMPROBAR_IGUAL(im.alfa[2], 0);
        COMPROBAR_IGUAL(im.alfa[3], 255);
    } else {
        COMPROBAR(im.alfa != NULL);
    }
    imagen_reducida_liberar(&im);
}

// /SMask y /Mask a la vez: los alfas se multiplican.
static void prueba_mask_y_smask(void) {
    static const uint8_t rgb[3] = {255, 255, 255};
    static const uint8_t gris[1] = {128};
    static const uint8_t visible[1] = {0x00};  // 0 = visible (§8.9.6.4)
    FuenteImagen suave = fuente(1, 1, 8, IM_ESPACIO_GRAY, 1, gris, 1);
    FuenteImagen dura = fuente(1, 1, 1, IM_ESPACIO_GRAY, 1, visible, 1);
    dura.mascara = 1;
    FuenteImagen f = fuente(1, 1, 8, IM_ESPACIO_RGB, 3, rgb, 3);
    f.smask = &suave;
    f.mascara_dura = &dura;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.alfa) COMPROBAR_IGUAL(im.alfa[0], 128);
    else COMPROBAR(im.alfa != NULL);
    imagen_reducida_liberar(&im);
}

static void prueba_reduccion(void) {
    ImagenReducida im;
    uint8_t datos[16];
    for (int i = 0; i < 16; i++) datos[i] = (uint8_t)i;
    FuenteImagen f = fuente(4, 4, 8, IM_ESPACIO_GRAY, 1, datos, 16);
    COMPROBAR(imagen_decodificar(&f, 2, 2, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 3);   // (0+1+4+5)/4 = 2,5
        COMPROBAR_IGUAL(im.rgb[3], 5);   // (2+3+6+7)/4 = 4,5
        COMPROBAR_IGUAL(im.rgb[6], 11);  // 10,5
        COMPROBAR_IGUAL(im.rgb[9], 13);  // 12,5
    }
    imagen_reducida_liberar(&im);

    uint8_t cinco[25];
    for (int i = 0; i < 25; i++) cinco[i] = (uint8_t)i;
    f = fuente(5, 5, 8, IM_ESPACIO_GRAY, 1, cinco, 25);
    COMPROBAR(imagen_decodificar(&f, 2, 2, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 3);   // 12/4
        COMPROBAR_IGUAL(im.rgb[3], 6);   // 33/6 = 5,5
        COMPROBAR_IGUAL(im.rgb[6], 16);  // 93/6 = 15,5
        COMPROBAR_IGUAL(im.rgb[9], 18);  // 162/9 = 18
    }
    imagen_reducida_liberar(&im);

    // Las filas se parten igual que las columnas: 5 -> 2 es [0,2) y [2,5).
    static const uint8_t columna[5] = {0, 1, 2, 3, 4};
    f = fuente(1, 5, 8, IM_ESPACIO_GRAY, 1, columna, 5);
    COMPROBAR(imagen_decodificar(&f, 1, 2, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 1);  // (0+1)/2 = 0,5
        COMPROBAR_IGUAL(im.rgb[3], 3);  // (2+3+4)/3 = 3
    }
    imagen_reducida_liberar(&im);
}

// La proporción exacta del gigapixel: cajas de 46x46.
static void prueba_cajas_46(void) {
    enum { LADO = 92 };
    uint8_t *datos = a_malloc(LADO * LADO);
    if (!datos) {
        COMPROBAR(datos != NULL);
        return;
    }
    for (int y = 0; y < LADO; y++)
        for (int x = 0; x < LADO; x++) datos[y * LADO + x] = (uint8_t)(x + y);
    FuenteImagen f = fuente(LADO, LADO, 8, IM_ESPACIO_GRAY, 1, datos, LADO * LADO);
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 2, 2, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 45);           // media de x+y en 0..45
        COMPROBAR_IGUAL(im.rgb[3], 91);           // x 46..91, y 0..45
        COMPROBAR_IGUAL(im.rgb[6], 91);           // x 0..45, y 46..91
        COMPROBAR_IGUAL(im.rgb[9], 137);          // x, y en 46..91
    }
    imagen_reducida_liberar(&im);
    free(datos);
}

// Formato común (RGB de 8 bits): las cajas se suman directamente desde la
// fila de muestras, sin fila RGB intermedia; las medias son conocidas.
static void prueba_rgb_reduccion(void) {
    static const uint8_t datos[2 * 4 * 3] = {
        10, 20, 30, 30, 40, 50, 50, 60, 70, 70, 80, 90,
        20, 30, 40, 40, 50, 60, 60, 70, 80, 80, 90, 100,
    };
    FuenteImagen f = fuente(4, 2, 8, IM_ESPACIO_RGB, 3, datos, sizeof datos);
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 25);
        COMPROBAR_IGUAL(im.rgb[1], 35);
        COMPROBAR_IGUAL(im.rgb[2], 45);
        COMPROBAR_IGUAL(im.rgb[3], 65);
        COMPROBAR_IGUAL(im.rgb[4], 75);
        COMPROBAR_IGUAL(im.rgb[5], 85);
    }
    imagen_reducida_liberar(&im);

    // Una única caja con toda la imagen.
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 45);
        COMPROBAR_IGUAL(im.rgb[1], 55);
        COMPROBAR_IGUAL(im.rgb[2], 65);
    }
    imagen_reducida_liberar(&im);

    // Un /Decode identidad no cambia nada: se conserva la ruta rápida.
    static const double identidad[6] = {0.0, 1.0, 0.0, 1.0, 0.0, 1.0};
    FuenteImagen g = f;
    g.decodifica = identidad;
    g.n_decodifica = 6;
    COMPROBAR(imagen_decodificar(&g, 2, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 25);
        COMPROBAR_IGUAL(im.rgb[1], 35);
        COMPROBAR_IGUAL(im.rgb[2], 45);
    }
    imagen_reducida_liberar(&im);
}

static void prueba_predictor_png(void) {
    // 4x2 en gris con predictor PNG (12): la segunda fila es Up sobre la primera.
    static const uint8_t datos[10] = {0, 10, 20, 30, 40, 2, 1, 1, 1, 1};
    FuenteImagen f = fuente(4, 2, 8, IM_ESPACIO_GRAY, 1, datos, sizeof datos);
    f.predictor = 12;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 4, 2, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 10);
        COMPROBAR_IGUAL(im.rgb[3], 20);
        COMPROBAR_IGUAL(im.rgb[6], 30);
        COMPROBAR_IGUAL(im.rgb[9], 40);
        COMPROBAR_IGUAL(im.rgb[12], 11);
        COMPROBAR_IGUAL(im.rgb[15], 21);
        COMPROBAR_IGUAL(im.rgb[18], 31);
        COMPROBAR_IGUAL(im.rgb[21], 41);
    }
    imagen_reducida_liberar(&im);
}

static void prueba_predictor_tiff(void) {
    // 2x1 en RGB con predictor TIFF (2): diferencia horizontal por componente.
    // La fila codificada {10,20,30, 5,5,5} se convierte en {10,20,30, 15,25,35}.
    static const uint8_t datos[6] = {10, 20, 30, 5, 5, 5};
    FuenteImagen f = fuente(2, 1, 8, IM_ESPACIO_RGB, 3, datos, 6);
    f.predictor = 2;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 10);
        COMPROBAR_IGUAL(im.rgb[1], 20);
        COMPROBAR_IGUAL(im.rgb[2], 30);
        COMPROBAR_IGUAL(im.rgb[3], 15);
        COMPROBAR_IGUAL(im.rgb[4], 25);
        COMPROBAR_IGUAL(im.rgb[5], 35);
    }
    imagen_reducida_liberar(&im);
}

static void prueba_asciihex(void) {
    static const uint8_t datos[] = "486f6c61>";  // "Hola"
    FuenteImagen f = fuente(4, 1, 8, IM_ESPACIO_GRAY, 1, datos, sizeof datos - 1);
    f.filtros[0] = IM_FILTRO_ASCIIHEX;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 4, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 'H');
        COMPROBAR_IGUAL(im.rgb[3], 'o');
        COMPROBAR_IGUAL(im.rgb[6], 'l');
        COMPROBAR_IGUAL(im.rgb[9], 'a');
    }
    imagen_reducida_liberar(&im);
}

static void prueba_ascii85(void) {
    static const uint8_t datos[] = "88i<Q~>";  // "Hola"
    FuenteImagen f = fuente(4, 1, 8, IM_ESPACIO_GRAY, 1, datos, sizeof datos - 1);
    f.filtros[0] = IM_FILTRO_ASCII85;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 4, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 'H');
        COMPROBAR_IGUAL(im.rgb[3], 'o');
        COMPROBAR_IGUAL(im.rgb[6], 'l');
        COMPROBAR_IGUAL(im.rgb[9], 'a');
    }
    imagen_reducida_liberar(&im);
}

static void prueba_runlength(void) {
    static const uint8_t datos[] = {2, 'a', 'b', 'c', 254, 'z', 128};  // "abczzz"
    FuenteImagen f = fuente(6, 1, 8, IM_ESPACIO_GRAY, 1, datos, sizeof datos);
    f.filtros[0] = IM_FILTRO_RUNLENGTH;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 6, 1, &im) == A_OK);
    if (im.rgb) {
        COMPROBAR_IGUAL(im.rgb[0], 'a');
        COMPROBAR_IGUAL(im.rgb[3], 'b');
        COMPROBAR_IGUAL(im.rgb[6], 'c');
        COMPROBAR_IGUAL(im.rgb[9], 'z');
        COMPROBAR_IGUAL(im.rgb[12], 'z');
        COMPROBAR_IGUAL(im.rgb[15], 'z');
    }
    imagen_reducida_liberar(&im);
}

static void prueba_lzw(void) {
    // Códigos 256, 'A', 'B', 258, 260, 257 en 9 bits, MSB primero: "ABABABA".
    static const uint8_t datos[7] = {0x80, 0x10, 0x48, 0x50, 0x28, 0x24, 0x04};
    FuenteImagen f = fuente(7, 1, 8, IM_ESPACIO_GRAY, 1, datos, sizeof datos);
    f.filtros[0] = IM_FILTRO_LZW;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 7, 1, &im) == A_OK);
    if (im.rgb) {
        static const char esperado[] = "ABABABA";
        for (int i = 0; i < 7; i++) COMPROBAR_IGUAL(im.rgb[i * 3], esperado[i]);
    }
    imagen_reducida_liberar(&im);
}

static void prueba_flate(void) {
    enum { N = 256 };
    uint8_t texto[N];
    for (int i = 0; i < N; i++) texto[i] = (uint8_t)(i * 7);
    uint8_t comprimido[1024];
    ImagenReducida im;

    // Bloques almacenados.
    size_t n = zlib_almacenado(texto, N, comprimido);
    FuenteImagen f = fuente(N, 1, 8, IM_ESPACIO_GRAY, 1, comprimido, n);
    f.filtros[0] = IM_FILTRO_FLATE;
    COMPROBAR(imagen_decodificar(&f, N, 1, &im) == A_OK);
    if (im.rgb)
        for (int i = 0; i < N; i++) COMPROBAR_IGUAL(im.rgb[i * 3], texto[i]);
    imagen_reducida_liberar(&im);

    // Bloque de Huffman fijo.
    n = zlib_fijo(texto, N, comprimido);
    f = fuente(N, 1, 8, IM_ESPACIO_GRAY, 1, comprimido, n);
    f.filtros[0] = IM_FILTRO_FLATE;
    COMPROBAR(imagen_decodificar(&f, N, 1, &im) == A_OK);
    if (im.rgb)
        for (int i = 0; i < N; i++) COMPROBAR_IGUAL(im.rgb[i * 3], texto[i]);
    imagen_reducida_liberar(&im);
}

static void prueba_dibujo(void) {
    uint8_t cuadro[12] = {255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255};
    ImagenReducida im = {2, 2, cuadro, NULL};
    Lienzo *l = lienzo_nuevo(4, 4);
    COMPROBAR(l != NULL);
    if (!l) return;
    Matriz m = {4, 0, 0, -4, 0, 4};  // el cuadrado unidad ocupa 4x4, y hacia abajo
    uint8_t rgb[4 * 4 * 3];

    COMPROBAR(imagen_dibujar_reducida(&im, l, m, rect_vacio()) == A_OK);
    lienzo_a_rgb(l, rgb);
    COMPROBAR_IGUAL(rgb[0], 255);  // arriba a la izquierda: rojo
    COMPROBAR_IGUAL(rgb[1], 0);
    COMPROBAR_IGUAL(rgb[2], 0);
    COMPROBAR_IGUAL(rgb[3 * 3 + 1], 255);              // arriba a la derecha: verde
    COMPROBAR_IGUAL(rgb[(3 * 4) * 3 + 2], 255);        // abajo a la izquierda: azul
    COMPROBAR_IGUAL(rgb[(3 * 4 + 3) * 3], 255);        // abajo a la derecha: blanco

    // Con recorte no se toca lo que cae fuera.
    lienzo_borrar(l);
    COMPROBAR(imagen_dibujar_reducida(&im, l, m, (Rect){2, 2, 4, 4}) == A_OK);
    COMPROBAR_IGUAL(lienzo_datos(l)[0], 0);
    lienzo_a_rgb(l, rgb);
    COMPROBAR_IGUAL(rgb[(3 * 4 + 3) * 3], 255);

    // Lienzo en coma flotante: alfa premultiplicado.
    Lienzo *lf = lienzo_nuevo_float(4, 4);
    COMPROBAR(lf != NULL);
    if (lf) {
        COMPROBAR(imagen_dibujar_reducida(&im, lf, m, rect_vacio()) == A_OK);
        float *datosf = lienzo_datos_float(lf);
        if (datosf) {
            COMPROBAR(datosf[0] > 0.99f);  // rojo opaco en la esquina
            COMPROBAR(datosf[3] > 0.99f);  // alfa
        } else {
            COMPROBAR(datosf != NULL);
        }
        lienzo_libre(lf);
    }

    // Y a través del puente pdf_imagen_fuente.
    static const uint8_t rgb4[12] = {255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255};
    FuenteImagen f = fuente(2, 2, 8, IM_ESPACIO_RGB, 3, rgb4, 12);
    lienzo_borrar(l);
    COMPROBAR(imagen_dibujar(NULL, (const PdfObj *)&f, l, m, rect_vacio()) == A_OK);
    lienzo_a_rgb(l, rgb);
    COMPROBAR_IGUAL(rgb[0], 255);
    COMPROBAR_IGUAL(rgb[(3 * 4 + 3) * 3], 255);
    lienzo_libre(l);
}

// Dibujo con alfa: la interpolación es premultiplicada y no arrastra color de
// los píxeles transparentes (sin halo).
static void prueba_dibujo_alfa(void) {
    // 2x1: rojo opaco y blanco transparente.
    static uint8_t pix[6] = {255, 0, 0, 255, 255, 255};
    static uint8_t alfa[2] = {255, 0};
    ImagenReducida im = {2, 1, pix, alfa};
    Lienzo *l = lienzo_nuevo(1, 1);
    COMPROBAR(l != NULL);
    if (!l) return;
    Matriz m = {1, 0, 0, 1, 0, 0};
    COMPROBAR(imagen_dibujar_reducida(&im, l, m, rect_vacio()) == A_OK);
    const uint8_t *d = lienzo_datos(l);
    // Mitad de cada píxel: alfa 128 y rojo puro premultiplicado (128, 0, 0),
    // no la media ingenua del color (255, 128, 128).
    COMPROBAR_IGUAL(d[0], 128);
    COMPROBAR_IGUAL(d[1], 0);
    COMPROBAR_IGUAL(d[2], 0);
    COMPROBAR_IGUAL(d[3], 128);
    lienzo_libre(l);
}

// Dos dibujos de la misma imagen: imagen_dibujar libera en cada llamada lo que
// le entrega el puente (los datos y los de su /SMask y su /Mask), así que la
// segunda no toca memoria liberada y al terminar no queda nada vivo. Con ASan
// (detect_leaks) una fuga o un doble libre se ven al salir.
static void prueba_dibujo_repetido(void) {
    static const uint8_t rgb[3] = {255, 0, 0};
    static const uint8_t gris[1] = {128};
    static const uint8_t visible[1] = {0x00};  // 0 = visible (§8.9.6.4)
    FuenteImagen mascara = fuente(1, 1, 8, IM_ESPACIO_GRAY, 1, gris, 1);
    FuenteImagen dura = fuente(1, 1, 1, IM_ESPACIO_GRAY, 1, visible, 1);
    dura.mascara = 1;
    FuenteImagen f = fuente(1, 1, 8, IM_ESPACIO_RGB, 3, rgb, 3);
    f.smask = &mascara;
    f.mascara_dura = &dura;
    Lienzo *l = lienzo_nuevo(1, 1);
    COMPROBAR(l != NULL);
    if (!l) return;
    Matriz m = {1, 0, 0, 1, 0, 0};
    for (int i = 0; i < 2; i++) {
        lienzo_borrar(l);
        COMPROBAR(imagen_dibujar(NULL, (const PdfObj *)&f, l, m, rect_vacio()) == A_OK);
        const uint8_t *d = lienzo_datos(l);
        // Rojo premultiplicado por el alfa del /SMask (128/255), que la /Mask
        // visible no cambia.
        COMPROBAR_IGUAL(d[0], 128);
        COMPROBAR_IGUAL(d[3], 128);
    }
    lienzo_libre(l);
}

#ifdef ANACLETO_PRUEBAS
// La ruta NEON de la suma de cajas frente a la escalar, con un ancho que no es
// múltiplo del bloque de 16 píxeles y una caja que obliga a volcar los
// acumuladores de 16 bits.
static void prueba_neon_escalar(void) {
    enum { ANCHO = 37, ALTO = 2 };
    uint8_t datos[ANCHO * ALTO * 3];
    for (int i = 0; i < (int)sizeof datos; i++) datos[i] = (uint8_t)(i * 37 + 11);
    FuenteImagen f = fuente(ANCHO, ALTO, 8, IM_ESPACIO_RGB, 3, datos, sizeof datos);
    ImagenReducida escalar, neon;

    // Cajas de 18 y 19 px: hay bloque NEON y sobra una cola que no lo es.
    imagen_ruta_neon(0);
    COMPROBAR(imagen_decodificar(&f, 2, 1, &escalar) == A_OK);
    imagen_ruta_neon(1);
    COMPROBAR(imagen_decodificar(&f, 2, 1, &neon) == A_OK);
    int iguales = escalar.rgb != NULL && neon.rgb != NULL &&
                  escalar.ancho == neon.ancho && escalar.alto == neon.alto;
    if (iguales)
        for (int i = 0; i < escalar.ancho * escalar.alto * 3; i++)
            iguales = iguales && escalar.rgb[i] == neon.rgb[i];
    COMPROBAR(iguales);
    imagen_reducida_liberar(&escalar);
    imagen_reducida_liberar(&neon);

    // Caja de más de 2048 píxeles: el acumulador NEON de 16 bits se vuelca.
    enum { GRANDE = 4099 };
    uint8_t *ancha = a_malloc(GRANDE * 3);
    if (!ancha) {
        COMPROBAR(ancha != NULL);
        imagen_ruta_neon(1);
        return;
    }
    for (int i = 0; i < GRANDE * 3; i++) ancha[i] = (uint8_t)(i % 251);
    FuenteImagen g = fuente(GRANDE, 1, 8, IM_ESPACIO_RGB, 3, ancha, GRANDE * 3);
    imagen_ruta_neon(0);
    COMPROBAR(imagen_decodificar(&g, 1, 1, &escalar) == A_OK);
    imagen_ruta_neon(1);
    COMPROBAR(imagen_decodificar(&g, 1, 1, &neon) == A_OK);
    COMPROBAR(escalar.rgb && neon.rgb && escalar.rgb[0] == neon.rgb[0] &&
              escalar.rgb[1] == neon.rgb[1] && escalar.rgb[2] == neon.rgb[2]);
    imagen_reducida_liberar(&escalar);
    imagen_reducida_liberar(&neon);
    free(ancha);
    imagen_ruta_neon(1);
}
#endif

static void prueba_medir(void) {
    FuenteImagen f = fuente(46341, 46341, 8, IM_ESPACIO_RGB, 3, NULL, 0);
    CuentaImagen c;
    COMPROBAR(imagen_medir(&f, &c) == A_OK);
    COMPROBAR_IGUAL(c.pixeles, 2147488281ULL);  // 46341² desborda 32 bits
    COMPROBAR(c.pixeles > 0x7fffffffULL);
    COMPROBAR_IGUAL(c.bytes, 6442464843ULL);    // 139023 bytes por fila x 46341
}

// /Width mentiroso con un flujo corto: no se reserva una fila de gigabytes ni
// se toca memoria por el tamaño declarado; se rechaza por el tope.
static void prueba_fila_mentirosa(void) {
    static const uint8_t datos[1] = {0};
    ImagenReducida im;

    // 2.000 M px x 3 componentes x 8 bits: 6 GB de muestras por fila.
    FuenteImagen f = fuente(2000000000, 1, 8, IM_ESPACIO_RGB, 3, datos, 1);
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_ERR_LIMITE);
    imagen_reducida_liberar(&im);

    // Muestras pequeñas (30 M px a 1 bit: 3,75 MB) pero 90 MB de RGB
    // intermedio: tampoco se reserva.
    f = fuente(30000000, 1, 1, IM_ESPACIO_GRAY, 1, datos, 1);
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_ERR_LIMITE);
    imagen_reducida_liberar(&im);
}

static void prueba_rechazos(void) {
    static const uint8_t datos[1] = {0};
    ImagenReducida im;

    FuenteImagen f = fuente(1, 1, 8, IM_ESPACIO_RGB, 3, datos, 1);
    f.filtros[0] = IM_FILTRO_DCT;
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_ERR_FORMATO);  // no es JPEG
    imagen_reducida_liberar(&im);

    f = fuente(1, 1, 3, IM_ESPACIO_RGB, 3, datos, 1);  // 3 bits no existe
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_ERR_FORMATO);
    imagen_reducida_liberar(&im);

    f = fuente(4, 2, 8, IM_ESPACIO_GRAY, 1, datos, 1);  // faltan 7 bytes
    COMPROBAR(imagen_decodificar(&f, 4, 2, &im) == A_ERR_FORMATO);
    imagen_reducida_liberar(&im);

    // Paleta declarada más corta de lo que se va a leer (2 entradas x RGB).
    static const uint8_t pal2[6] = {0, 0, 0, 0, 0, 0};
    f = fuente(1, 1, 8, IM_ESPACIO_RGB, 1, datos, 1);
    f.indexed = 1;
    f.n_entradas = 2;
    f.paleta = pal2;
    f.n_paleta = 5;
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_ERR_FORMATO);
    imagen_reducida_liberar(&im);

    // /Decode sin los dos valores de su única componente.
    static const double d2[2] = {0.0, 1.0};
    f = fuente(1, 1, 8, IM_ESPACIO_GRAY, 1, datos, 1);
    f.decodifica = d2;
    f.n_decodifica = 1;
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_ERR_FORMATO);
    imagen_reducida_liberar(&im);

    // Clave de color sin los dos valores de cada componente de RGB.
    static const double clave[2] = {0.0, 255.0};
    f = fuente(1, 1, 8, IM_ESPACIO_RGB, 3, datos, 1);
    f.clave_color = clave;
    f.n_clave_color = 2;  // hacen falta 6
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_ERR_FORMATO);
    imagen_reducida_liberar(&im);
}

static void prueba_bpc16(void) {
    // 16 bits big-endian gris: 0, 32768, 65535 -> 0, 128, 255.
    static const uint8_t gris[6] = {0x00, 0x00, 0x80, 0x00, 0xFF, 0xFF};
    FuenteImagen f = fuente(3, 1, 16, IM_ESPACIO_GRAY, 1, gris, sizeof gris);
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 3, 1, &im) == A_OK);
    COMPROBAR_IGUAL(im.rgb[0], 0);
    COMPROBAR_IGUAL(im.rgb[3], 128);
    COMPROBAR_IGUAL(im.rgb[6], 255);
    imagen_reducida_liberar(&im);

    // 16 bits con PNG predictor Up (12) en 2 filas de 2 píxeles gris.
    static const uint8_t png[10] = {
        0x00, 0x10, 0x00, 0x20, 0x00,
        0x02, 0x10, 0x00, 0x20, 0x00,
    };
    f = fuente(2, 2, 16, IM_ESPACIO_GRAY, 1, png, sizeof png);
    f.predictor = 12;
    COMPROBAR(imagen_decodificar(&f, 2, 2, &im) == A_OK);
    COMPROBAR_IGUAL(im.rgb[0], 16);
    COMPROBAR_IGUAL(im.rgb[3], 32);
    COMPROBAR_IGUAL(im.rgb[6], 32);
    COMPROBAR_IGUAL(im.rgb[9], 64);
    imagen_reducida_liberar(&im);

    // 16 bits con TIFF predictor 2 (diferencia horizontal por muestra BE).
    static const uint8_t tiff[4] = {0x10, 0x00, 0x10, 0x00};  // -> 0x1000, 0x2000
    f = fuente(2, 1, 16, IM_ESPACIO_GRAY, 1, tiff, sizeof tiff);
    f.predictor = 2;
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    COMPROBAR_IGUAL(im.rgb[0], 16);
    COMPROBAR_IGUAL(im.rgb[3], 32);
    imagen_reducida_liberar(&im);

    // /SMask de 16 bits sobre RGB8.
    static const uint8_t rgb[3] = {255, 0, 0};
    static const uint8_t sm16[2] = {0x80, 0x00};
    FuenteImagen sm = fuente(1, 1, 16, IM_ESPACIO_GRAY, 1, sm16, sizeof sm16);
    f = fuente(1, 1, 8, IM_ESPACIO_RGB, 3, rgb, sizeof rgb);
    f.smask = &sm;
    COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
    COMPROBAR(im.alfa != NULL);
    if (im.alfa) COMPROBAR_IGUAL(im.alfa[0], 128);
    imagen_reducida_liberar(&im);
}

static void prueba_mascara_fina_y_cruzada(void) {
    // Base 2x2 con máscara 256x256 (bandas en [72,120) y [136,184): 75 % del centro).
    static const uint8_t base[12] = {50, 190, 210, 50, 190, 210, 50, 190, 210, 50, 190, 210};
    uint8_t *suave = a_calloc(256 * 256, 1);
    uint8_t *dura = a_malloc(32 * 256);
    COMPROBAR(suave && dura);
    if (!suave || !dura) {
        free(suave);
        free(dura);
        return;
    }
    memset(dura, 0xFF, 32 * 256);
    for (int y = 0; y < 256; y++) {
        for (int x = 0; x < 256; x++) {
            int ver = (x >= 72 && x < 120) || (x >= 136 && x < 184);
            if (ver) {
                suave[y * 256 + x] = 255;
                dura[y * 32 + (x >> 3)] &= (uint8_t)~(1u << (7 - (x & 7)));
            }
        }
    }
    FuenteImagen sm = fuente(256, 256, 8, IM_ESPACIO_GRAY, 1, suave, 256 * 256);
    FuenteImagen f = fuente(2, 2, 8, IM_ESPACIO_RGB, 3, base, sizeof base);
    f.smask = &sm;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 200, 100, &im) == A_OK);
    COMPROBAR_IGUAL(im.ancho, 200);
    COMPROBAR_IGUAL(im.alto, 100);
    if (im.alfa) {
        uint64_t sum = 0, cnt = 0;
        for (int y = 0; y < im.alto; y++)
            for (int x = im.ancho / 4; x < im.ancho * 3 / 4; x++) {
                sum += im.alfa[y * im.ancho + x];
                cnt++;
            }
        int media = (int)(sum / cnt);
        COMPROBAR(media >= 180 && media <= 202);  // ~191 (0.75 * 255)
    }
    imagen_reducida_liberar(&im);

    FuenteImagen md = fuente(256, 256, 1, IM_ESPACIO_GRAY, 1, dura, 32 * 256);
    md.mascara = 1;
    f.smask = NULL;
    f.mascara_dura = &md;
    COMPROBAR(imagen_decodificar(&f, 200, 100, &im) == A_OK);
    COMPROBAR_IGUAL(im.ancho, 200);
    COMPROBAR_IGUAL(im.alto, 100);
    if (im.alfa) {
        uint64_t sum = 0, cnt = 0;
        for (int y = 0; y < im.alto; y++)
            for (int x = im.ancho / 4; x < im.ancho * 3 / 4; x++) {
                sum += im.alfa[y * im.ancho + x];
                cnt++;
            }
        int media = (int)(sum / cnt);
        COMPROBAR(media >= 180 && media <= 202);
    }
    imagen_reducida_liberar(&im);
    free(suave);
    free(dura);

    // Cruzada: 1x65536 con /SMask 65536x1 no expande a 65536x65536.
    uint8_t *col = a_calloc(65536, 1);
    uint8_t *row = a_malloc(65536);
    COMPROBAR(col && row);
    if (col && row) {
        memset(row, 128, 65536);
        FuenteImagen smc = fuente(65536, 1, 8, IM_ESPACIO_GRAY, 1, row, 65536);
        FuenteImagen fc = fuente(1, 65536, 8, IM_ESPACIO_GRAY, 1, col, 65536);
        fc.smask = &smc;
        COMPROBAR(imagen_decodificar(&fc, 200, 200, &im) == A_OK);
        COMPROBAR_IGUAL(im.ancho, 200);
        COMPROBAR_IGUAL(im.alto, 200);
        if (im.alfa) COMPROBAR_IGUAL(im.alfa[0], 128);
        imagen_reducida_liberar(&im);
    }
    free(col);
    free(row);
}

static void conv_dos_a_rgb(void *ctx, const float *e, int n, uint8_t *rgb) {
    (void)ctx;
    float a = n > 0 ? e[0] : 0.f;
    float b = n > 1 ? e[1] : 0.f;
    float c = a * (1.f - b);
    rgb[0] = (uint8_t)(a * 255.f + 0.5f);
    rgb[1] = (uint8_t)(b * 255.f + 0.5f);
    rgb[2] = (uint8_t)(c * 255.f + 0.5f);
}

static void prueba_color_callback(void) {
    static const uint8_t datos[4] = {255, 0, 128, 255};
    FuenteImagen f = fuente(2, 1, 8, IM_ESPACIO_GRAY, 2, datos, sizeof datos);
    f.color_convertir_fn = conv_dos_a_rgb;
    ImagenReducida im;
    COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
    COMPROBAR_IGUAL(im.rgb[0], 255);
    COMPROBAR_IGUAL(im.rgb[1], 0);
    COMPROBAR_IGUAL(im.rgb[2], 255);
    COMPROBAR_IGUAL(im.rgb[3], 128);
    COMPROBAR_IGUAL(im.rgb[4], 255);
    COMPROBAR_IGUAL(im.rgb[5], 0);
    imagen_reducida_liberar(&im);

    // Indexed con base de 2 componentes y callback.
    static const uint8_t pal[4] = {255, 0, 0, 255};
    static const uint8_t idx[2] = {0, 1};
    FuenteImagen fi = fuente(2, 1, 8, IM_ESPACIO_GRAY, 1, idx, sizeof idx);
    fi.indexed = 1;
    fi.n_entradas = 2;
    fi.paleta = pal;
    fi.n_paleta = sizeof pal;
    fi.color_componentes = 2;
    fi.color_convertir_fn = conv_dos_a_rgb;
    COMPROBAR(imagen_decodificar(&fi, 2, 1, &im) == A_OK);
    COMPROBAR_IGUAL(im.rgb[0], 255);
    COMPROBAR_IGUAL(im.rgb[1], 0);
    COMPROBAR_IGUAL(im.rgb[2], 255);
    COMPROBAR_IGUAL(im.rgb[3], 0);
    COMPROBAR_IGUAL(im.rgb[4], 255);
    COMPROBAR_IGUAL(im.rgb[5], 0);
    imagen_reducida_liberar(&im);
}

int main(void) {
    prueba_gris();
    prueba_bpc();
    prueba_bpc16();
    prueba_rgb();
    prueba_cmyk();
    prueba_decode();
    prueba_indexed();
    prueba_color_callback();
    prueba_mascara();
    prueba_smask();
    prueba_mask_clave();
    prueba_mask_imagen();
    prueba_mask_y_smask();
    prueba_mascara_fina_y_cruzada();
    prueba_reduccion();
    prueba_cajas_46();
    prueba_rgb_reduccion();
    prueba_predictor_png();
    prueba_predictor_tiff();
    prueba_asciihex();
    prueba_ascii85();
    prueba_runlength();
    prueba_lzw();
    prueba_flate();
    prueba_dibujo();
    prueba_dibujo_alfa();
    prueba_dibujo_repetido();
#ifdef ANACLETO_PRUEBAS
    prueba_neon_escalar();
#endif
    prueba_medir();
    prueba_fila_mentirosa();
    prueba_rechazos();
    printf("%d comprobaciones, %d fallos\n", comprobaciones, fallos);
    return fallos ? 1 : 0;
}
