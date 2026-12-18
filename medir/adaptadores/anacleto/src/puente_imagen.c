// Puente entre el analizador (pdf.h) y el módulo de imágenes (imagen.h).
//
// Ataca el gigapixel y todas las imágenes de la arena: traduce un XObject de
// imagen a FuenteImagen (dimensiones, muestras, espacio de color, /Decode,
// /ImageMask, /SMask, /Mask) sin reservar estructuras propias. El flujo de datos
// lo entrega pdf_stream, que ya aplica los filtros que entiende pdf.c y los
// predictores; solo quedan declarados en `filtros` los filtros que pdf_stream
// deja pendientes (DCT, JPX o desconocidos), y `predictor` vale 1 porque el
// predictor, si lo había, ya se aplicó.
//
// MEMORIA (imagen.h no tiene destructor y este módulo no lo añade):
// - `paleta` es prestada del documento: apunta a la cadena /Lookup (vive hasta
//   pdf_cerrar) o a la ranura de este hilo si /Lookup es un flujo.
// - `decodifica`, `smask`, `mascara_dura` y `clave_color` apuntan a ranuras
//   _Thread_local: no se reserva memoria y valen hasta la siguiente llamada de
//   nivel superior a pdf_imagen_fuente en el mismo hilo. El dibujo las consume
//   al momento.
// - `datos` es el búfer que devuelve pdf_stream: no es del documento y lo
//   libera quien llama con free() cuando termina de decodificar (también el de
//   cada smask o mascara_dura). El puente no reserva nada por su cuenta.
// - `relleno` de una ImageMask es negro opaco: el color no stroking real está
//   en el estado gráfico y no forma parte de esta interfaz; quien lo tenga lo
//   sustituye después.

#include "imagen.h"

#include "color.h"
#include "pdf.h"

// Ranuras por hilo. La profundidad la marcan las máscaras anidadas (/SMask o
// /Mask de imagen); más allá se ignora la máscara.
#define PUENTE_PROFUNDIDAD 4
#define PUENTE_DECODE 8  // 2 valores por componente, hasta 4 componentes
#define PUENTE_PALETA (256 * 4)

static _Thread_local FuenteImagen puente_smask[PUENTE_PROFUNDIDAD];
static _Thread_local FuenteImagen puente_mascara[PUENTE_PROFUNDIDAD];
static _Thread_local double puente_decode[PUENTE_PROFUNDIDAD][PUENTE_DECODE];
static _Thread_local double puente_clave[PUENTE_PROFUNDIDAD][PUENTE_DECODE];
static _Thread_local uint8_t puente_paleta[PUENTE_PROFUNDIDAD][PUENTE_PALETA];
static _Thread_local int puente_profundidad;

// Número no negativo y entero (se trunca la parte decimal, como pdf_num).
static int leer_entero(const PdfObj *o, int64_t *v) {
    if (!o || pdf_tipo(o) != PDF_NUM) return 0;
    double x = pdf_num(o, 0.0);
    if (!(x >= 0.0) || x > 9.0e18) return 0;
    *v = (int64_t)x;
    return 1;
}

static ImEspacio espacio_por_componentes(int n) {
    if (n == 3) return IM_ESPACIO_RGB;
    if (n == 4) return IM_ESPACIO_CMYK;
    return IM_ESPACIO_GRAY;
}

// Traduce un ColorEspacio ya creado a lo que entiende FuenteImagen. FuenteImagen
// solo distingue gris, RGB y CMYK; los espacios ricos se reducen a su número de
// componentes (el perfil ICC y las funciones de tinte no se evalúan aquí).
static ImEspacio espacio_de_color(const ColorEspacio *cs, int *componentes) {
    int n = cs ? cs->n : 1;
    ImEspacio e = espacio_por_componentes(n);
    if (cs) {
        switch (cs->tipo) {
        case CE_GRAY:
        case CE_CALGRAY:
            e = IM_ESPACIO_GRAY;
            n = 1;
            break;
        case CE_RGB:
        case CE_CALRGB:
        case CE_LAB:
            e = IM_ESPACIO_RGB;
            n = 3;
            break;
        case CE_CMYK:
            e = IM_ESPACIO_CMYK;
            n = 4;
            break;
        case CE_ICCBASED:
            if (cs->base) e = espacio_de_color(cs->base, NULL);
            n = cs->n;  // las muestras del flujo son las que declara /N
            break;
        case CE_INDEXADO:
            if (cs->base) e = espacio_de_color(cs->base, &n);
            break;
        case CE_SEPARATION:
            e = IM_ESPACIO_GRAY;
            n = 1;
            break;
        default:  // DeviceN y desconocidos: manda el número de componentes
            e = espacio_por_componentes(n);
            break;
        }
    }
    if (componentes) *componentes = n;
    return e;
}

// /Indexed: la muestra es un índice y la paleta es la cadena /Lookup. Se lee a
// mano para no construir la tabla de colores entera, que con hival grande
// ocuparía de más.
static AEstado mirar_indexado(PdfDoc *d, const PdfObj *cs, FuenteImagen *f, int prof) {
    const PdfObj *base = pdf_array_get(cs, 1);
    const PdfObj *hi = pdf_array_get(cs, 2);
    const PdfObj *lookup = pdf_array_get(cs, 3);

    ColorEspacio *esp = color_espacio(d, base);
    int nb = 1;
    if (esp) espacio_de_color(esp, &nb);
    color_espacio_libre(esp);

    int64_t hival = 0;
    if (!leer_entero(hi, &hival)) hival = 0;
    if (hival > 255) hival = 255;  // FuenteImagen admite 256 entradas como mucho

    f->indexed = 1;
    f->componentes = 1;
    f->espacio = espacio_por_componentes(nb);
    f->n_entradas = (int)hival + 1;

    if (lookup && pdf_tipo(lookup) == PDF_CADENA) {
        // La cadena vive en el documento: no se copia.
        size_t n = 0;
        f->paleta = pdf_cadena(lookup, &n);
        f->n_paleta = n;
    } else if (lookup && pdf_tipo(lookup) == PDF_STREAM) {
        // Un flujo sí hay que copiarlo: se guarda en la ranura del hilo.
        size_t sn = 0;
        uint8_t *tmp = pdf_stream(lookup, &sn);
        if (tmp) {
            size_t cap = sizeof puente_paleta[prof];
            size_t k = sn < cap ? sn : cap;
            memcpy(puente_paleta[prof], tmp, k);
            free(tmp);
            f->paleta = puente_paleta[prof];
            f->n_paleta = k;
        }
    }
    return A_OK;
}

// Espacio de color de la imagen. Ausente equivale a DeviceGray (8.9.5.2).
static AEstado mirar_color(PdfDoc *d, const PdfObj *obj, FuenteImagen *f, int prof) {
    const PdfObj *cs = pdf_dict_get(obj, "ColorSpace");
    if (!cs) {
        f->espacio = IM_ESPACIO_GRAY;
        f->componentes = 1;
        return A_OK;
    }
    if (pdf_tipo(cs) == PDF_ARRAY) {
        const char *familia = pdf_nombre(pdf_array_get(cs, 0));
        if (familia && strcmp(familia, "Indexed") == 0) return mirar_indexado(d, cs, f, prof);
    }
    ColorEspacio *esp = color_espacio(d, cs);
    if (!esp) {
        // Pattern o un espacio que el módulo de color no dibuja: se queda en
        // gris de un componente, que es el defecto de la especificación.
        f->espacio = IM_ESPACIO_GRAY;
        f->componentes = 1;
        return A_OK;
    }
    f->espacio = espacio_de_color(esp, &f->componentes);
    color_espacio_libre(esp);
    return A_OK;
}

// /Decode: solo se guardan los valores numéricos del principio. n_decodifica es
// la longitud real leída, para que imagen.c pueda rechazar un array corto.
static void mirar_decode(const PdfObj *obj, FuenteImagen *f, int prof) {
    const PdfObj *dec = pdf_dict_get(obj, "Decode");
    if (!dec || pdf_tipo(dec) != PDF_ARRAY) return;
    int largo = pdf_array_len(dec);
    if (largo > PUENTE_DECODE) largo = PUENTE_DECODE;
    int k = 0;
    while (k < largo) {
        const PdfObj *e = pdf_array_get(dec, k);
        if (pdf_tipo(e) != PDF_NUM) break;
        puente_decode[prof][k] = pdf_num(e, 0.0);
        k++;
    }
    if (k > 0) {
        f->decodifica = puente_decode[prof];
        f->n_decodifica = k;
    }
}

static int filtro_ya_decodificado(const char *n) {
    return strcmp(n, "FlateDecode") == 0 || strcmp(n, "Fl") == 0 ||
           strcmp(n, "ASCIIHexDecode") == 0 || strcmp(n, "AHx") == 0 ||
           strcmp(n, "ASCII85Decode") == 0 || strcmp(n, "A85") == 0 ||
           strcmp(n, "RunLengthDecode") == 0 || strcmp(n, "RL") == 0 ||
           strcmp(n, "LZWDecode") == 0 || strcmp(n, "LZW") == 0;
}

static ImFiltro filtro_pendiente(const char *n) {
    if (strcmp(n, "DCTDecode") == 0 || strcmp(n, "DCT") == 0) return IM_FILTRO_DCT;
    if (strcmp(n, "JPXDecode") == 0) return IM_FILTRO_JPX;
    return IM_FILTRO_OTRO;
}

// pdf_stream corta en el primer filtro que no entiende: los anteriores ya se
// decodificaron y los que quedan (él y los siguientes) se declaran aquí para
// que imagen.c no vuelva a decodificar los primeros.
static void mirar_filtros(const PdfObj *obj, FuenteImagen *f) {
    const PdfObj *fs = pdf_dict_get(obj, "Filter");
    if (!fs) return;
    int total = pdf_tipo(fs) == PDF_ARRAY ? pdf_array_len(fs) : 1;
    int pendiente = 0;
    for (int i = 0; i < total; i++) {
        const PdfObj *e = pdf_tipo(fs) == PDF_ARRAY ? pdf_array_get(fs, i) : fs;
        const char *n = pdf_nombre(e);
        if (!n) continue;  // pdf_stream salta los elementos que no son nombres
        if (!pendiente && filtro_ya_decodificado(n)) continue;
        pendiente = 1;
        if (f->n_filtros < 4) f->filtros[f->n_filtros++] = filtro_pendiente(n);
    }
}

// /SMask suave: se rellena en la ranura de al lado, como mucho hasta la
// profundidad máxima (más allá se ignora la máscara).
static void mirar_smask(PdfDoc *d, const PdfObj *obj, FuenteImagen *f, int prof) {
    const PdfObj *sm = pdf_dict_get(obj, "SMask");
    if (!sm || prof + 1 >= PUENTE_PROFUNDIDAD) return;
    FuenteImagen *hijo = &puente_smask[prof + 1];
    memset(hijo, 0, sizeof *hijo);
    int antes = puente_profundidad;
    puente_profundidad = prof + 1;
    AEstado e = pdf_imagen_fuente(d, sm, hijo);
    puente_profundidad = antes;
    if (e == A_OK) f->smask = hijo;
    else memset(hijo, 0, sizeof *hijo);
}

// /Mask de array (clave de color): [min max] por componente del flujo, o del
// índice si la imagen es Indexed. Se guardan los valores tal cual (la muestra
// se compara cruda, antes de /Decode); n_clave_color declara los leídos para
// que imagen.c pueda rechazar un array corto.
static void mirar_clave_color(const PdfObj *mask, FuenteImagen *f, int prof) {
    int largo = pdf_array_len(mask);
    if (largo > PUENTE_DECODE) largo = PUENTE_DECODE;
    int k = 0;
    while (k < largo) {
        const PdfObj *e = pdf_array_get(mask, k);
        if (pdf_tipo(e) != PDF_NUM) break;
        puente_clave[prof][k] = pdf_num(e, 0.0);
        k++;
    }
    if (k > 0) {
        f->clave_color = puente_clave[prof];
        f->n_clave_color = k;
    }
}

// /Mask, que es una cosa u otra: clave de color (array) o máscara dura (flujo).
// La máscara dura es siempre un esténcil de 1 bit con /ImageMask implícita
// (8.9.6.4), aunque el diccionario no lo declare; su /Decode se respeta. Se
// rellena en la ranura de al lado, como el /SMask.
static void mirar_mask(PdfDoc *d, const PdfObj *obj, FuenteImagen *f, int prof) {
    const PdfObj *mask = pdf_dict_get(obj, "Mask");
    if (!mask) return;
    if (pdf_tipo(mask) == PDF_ARRAY) {
        mirar_clave_color(mask, f, prof);
        return;
    }
    if (pdf_tipo(mask) != PDF_STREAM || prof + 1 >= PUENTE_PROFUNDIDAD) return;
    FuenteImagen *hijo = &puente_mascara[prof + 1];
    memset(hijo, 0, sizeof *hijo);
    int antes = puente_profundidad;
    puente_profundidad = prof + 1;
    AEstado e = pdf_imagen_fuente(d, mask, hijo);
    puente_profundidad = antes;
    if (e != A_OK) {
        memset(hijo, 0, sizeof *hijo);
        return;
    }
    // Si el diccionario declaraba más canales, manda el primero: la muestra de
    // la máscara es la cobertura.
    hijo->mascara = 1;
    hijo->bpc = 1;
    hijo->componentes = 1;
    hijo->espacio = IM_ESPACIO_GRAY;
    hijo->indexed = 0;
    hijo->n_entradas = 0;
    hijo->paleta = NULL;
    hijo->n_paleta = 0;
    if (hijo->n_decodifica > 2) hijo->n_decodifica = 2;
    if (hijo->relleno.a == 0.f) hijo->relleno = (Color){0.f, 0.f, 0.f, 1.f};
    f->mascara_dura = hijo;
}

AEstado pdf_imagen_fuente(PdfDoc *d, const PdfObj *obj, FuenteImagen *f) {
    if (!d || !obj || !f) return A_ERR_FORMATO;
    memset(f, 0, sizeof *f);
    int prof = puente_profundidad;
    obj = pdf_resolver(d, obj);
    if (!obj || pdf_tipo(obj) != PDF_STREAM) return A_ERR_FORMATO;

    int64_t v = 0;
    if (!leer_entero(pdf_dict_get(obj, "Width"), &v) || v <= 0) return A_ERR_FORMATO;
    if (v > INT32_MAX) return A_ERR_LIMITE;
    f->ancho = v;
    if (!leer_entero(pdf_dict_get(obj, "Height"), &v) || v <= 0) return A_ERR_FORMATO;
    if (v > INT32_MAX) return A_ERR_LIMITE;
    f->alto = v;

    f->mascara = pdf_bool(pdf_dict_get(obj, "ImageMask"), 0) ? 1 : 0;
    if (f->mascara) {
        // Esténcil: 1 bit por muestra, sin espacio de color.
        f->bpc = 1;
        f->componentes = 1;
        f->espacio = IM_ESPACIO_GRAY;
        f->relleno = (Color){0.f, 0.f, 0.f, 1.f};
    } else {
        const PdfObj *bo = pdf_dict_get(obj, "BitsPerComponent");
        if (bo) {
            if (!leer_entero(bo, &v) || v < 1) return A_ERR_FORMATO;
            if (v > 16) return A_ERR_LIMITE;
            f->bpc = (int)v;
        } else {
            f->bpc = 8;  // DCT/JPX y documentos laxos
        }
        AEstado e = mirar_color(d, obj, f, prof);
        if (e != A_OK) return e;
    }

    mirar_decode(obj, f, prof);
    mirar_filtros(obj, f);
    f->predictor = 1;  // pdf_stream ya aplicó el /Predictor

    size_t n = 0;
    uint8_t *datos = pdf_stream(obj, &n);
    if (!datos) return A_ERR_FORMATO;
    f->datos = datos;
    f->n_datos = n;

    mirar_smask(d, obj, f, prof);
    mirar_mask(d, obj, f, prof);
    return A_OK;
}
