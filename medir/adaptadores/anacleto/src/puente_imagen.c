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
#include "jbig2.h"
#include "jpx.h"
#include "jit.h"
#include "pdf.h"

#include <math.h>
#include <pthread.h>

// Ranuras por hilo. La profundidad la marcan las máscaras anidadas (/SMask o
// /Mask de imagen); más allá se ignora la máscara.
#define PUENTE_PROFUNDIDAD 4
#define PUENTE_DECODE 64  // 2 valores por componente, hasta 32 componentes
#define PUENTE_PALETA (256 * 32)

static _Thread_local FuenteImagen puente_smask[PUENTE_PROFUNDIDAD];
static _Thread_local FuenteImagen puente_mascara[PUENTE_PROFUNDIDAD];
static _Thread_local double puente_decode[PUENTE_PROFUNDIDAD][PUENTE_DECODE];
static _Thread_local double puente_clave[PUENTE_PROFUNDIDAD][PUENTE_DECODE];
static _Thread_local float puente_matte[PUENTE_PROFUNDIDAD][PUENTE_DECODE];
static _Thread_local uint8_t puente_paleta[PUENTE_PROFUNDIDAD][PUENTE_PALETA];
static _Thread_local const PdfObj *puente_pila[PUENTE_PROFUNDIDAD];
static _Thread_local int puente_profundidad;

// Evaluador de respaldo de funciones tipo 4 para quienes llaman a
// pdf_imagen_fuente / imagen_dibujar sin pasar por contenido.c.
static int eval_func4_imagen(void *ctx, const PdfObj *funcion, int nin, const float *in,
                             int nout, float *out) {
    (void)ctx;
    if (!funcion || nin < 0 || nout < 0 || nin > 64 || nout > 64) return 0;
    size_t n = 0;
    uint8_t *codigo = pdf_stream(funcion, &n);
    if (!codigo) return 0;
    double entrada[64] = {0.0}, salida[64] = {0.0};
    for (int i = 0; i < nin; i++) entrada[i] = isfinite(in[i]) ? (double)in[i] : 0.0;
    int ok = jit_interpretar(codigo, n, entrada, nin, salida, nout) == 0;
    free(codigo);
    if (!ok) return 0;
    for (int i = 0; i < nout; i++) out[i] = isfinite(salida[i]) ? (float)salida[i] : 0.0f;
    return 1;
}

static pthread_once_t puente_func4_once = PTHREAD_ONCE_INIT;

static void puente_registrar_func4(void) {
    color_funcion4(eval_func4_imagen, NULL);
}

typedef struct {
    ColorEspacio *cs;
    int lab_paleta;
} PuenteColorCtx;

static void puente_color_convertir(void *ctx, const float *entrada, int n, uint8_t *rgb) {
    const PuenteColorCtx *pc = (const PuenteColorCtx *)ctx;
    if (!pc || !pc->cs || !entrada || !rgb) {
        if (rgb) rgb[0] = rgb[1] = rgb[2] = 0;
        return;
    }
    if (pc->lab_paleta && pc->cs->tipo == CE_LAB && n >= 3) {
        const float *r = pc->cs->rango;
        float e[3] = {
            entrada[0] * 100.0f,
            r[0] + entrada[1] * (r[1] - r[0]),
            r[2] + entrada[2] * (r[3] - r[2]),
        };
        color_convertir(pc->cs, e, 3, rgb);
        return;
    }
    if (pc->cs->tabla1 && n >= 1) {
        color_convertir_uno(pc->cs, entrada, rgb);
        return;
    }
    color_convertir(pc->cs, entrada, n, rgb);
}

static void puente_color_liberar(void *ctx) {
    PuenteColorCtx *pc = (PuenteColorCtx *)ctx;
    if (!pc) return;
    color_espacio_libre(pc->cs);
    free(pc);
}

static const ColorEspacio *espacio_efectivo(const ColorEspacio *cs) {
    int prof = 0;
    while (cs && cs->tipo == CE_ICCBASED && cs->base && prof++ < 8) cs = cs->base;
    return cs;
}

static int espacio_necesita_color(const ColorEspacio *cs) {
    int prof = 0;
    while (cs && prof++ < 8) {
        switch (cs->tipo) {
        case CE_GRAY:
        case CE_RGB:
        case CE_CMYK:
            return 0;
        case CE_ICCBASED:
            if (!cs->base) return 0;
            if (cs->base->n != cs->n) return 1;
            cs = cs->base;
            break;
        case CE_INDEXADO:
            cs = cs->base;
            break;
        default:
            return 1;
        }
    }
    return 0;
}

static int adjuntar_color(FuenteImagen *f, ColorEspacio *esp, int lab_paleta) {
    PuenteColorCtx *pc = a_malloc(sizeof *pc);
    if (!pc) return 0;
    pc->cs = esp;
    pc->lab_paleta = lab_paleta;
    f->color_convertir_fn = puente_color_convertir;
    f->color_liberar_fn = puente_color_liberar;
    f->color_ctx = pc;
    return 1;
}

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

// Traduce un ColorEspacio ya creado a lo que entiende FuenteImagen. Los
// espacios ricos mantienen su ColorEspacio en f->color_ctx para evaluarse
// píxel a píxel en imagen.c.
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
static AEstado mirar_indexado(PdfDoc *d, const PdfObj *cs, FuenteImagen *f, int prof,
                              const PdfObj *const def_cs[3]) {
    const PdfObj *base = pdf_array_get(cs, 1);
    const PdfObj *hi = pdf_array_get(cs, 2);
    const PdfObj *lookup = pdf_array_get(cs, 3);

    pthread_once(&puente_func4_once, puente_registrar_func4);
    ColorPorDefecto cdef = {0};
    const ColorPorDefecto *pdef = NULL;
    if (def_cs) {
        cdef.gris = def_cs[0];
        cdef.rgb = def_cs[1];
        cdef.cmyk = def_cs[2];
        pdef = &cdef;
    }
    ColorEspacio *esp = color_espacio_con_defecto(d, base, pdef);
    int nb = 1;
    if (esp) espacio_de_color(esp, &nb);

    int64_t hival = 0;
    if (!leer_entero(hi, &hival)) hival = 0;
    if (hival > 255) hival = 255;  // FuenteImagen admite 256 entradas como mucho

    f->indexed = 1;
    f->componentes = 1;
    f->espacio = espacio_por_componentes(nb);
    f->color_componentes = nb;
    f->n_entradas = (int)hival + 1;

    if (esp && espacio_necesita_color(esp)) {
        const ColorEspacio *ef = espacio_efectivo(esp);
        int lab_pal = ef && ef->tipo == CE_LAB;
        if (!adjuntar_color(f, esp, lab_pal)) color_espacio_libre(esp);
    } else {
        color_espacio_libre(esp);
    }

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
static AEstado mirar_color(PdfDoc *d, const PdfObj *obj, FuenteImagen *f, int prof,
                           const PdfObj *const def_cs[3]) {
    const PdfObj *cs = pdf_dict_get(obj, "ColorSpace");
    ColorPorDefecto cdef = {0};
    const ColorPorDefecto *pdef = NULL;
    if (def_cs) {
        cdef.gris = def_cs[0];
        cdef.rgb = def_cs[1];
        cdef.cmyk = def_cs[2];
        pdef = &cdef;
    }
    if (!cs) {
        if (def_cs && def_cs[0]) {
            pthread_once(&puente_func4_once, puente_registrar_func4);
            ColorEspacio *esp = color_espacio_con_defecto(d, def_cs[0], pdef);
            if (esp && color_componentes(esp) == 1) {
                f->espacio = espacio_de_color(esp, &f->componentes);
                if (espacio_necesita_color(esp)) {
                    if (!adjuntar_color(f, esp, 0)) color_espacio_libre(esp);
                } else {
                    color_espacio_libre(esp);
                }
                return A_OK;
            }
            color_espacio_libre(esp);
        }
        f->espacio = IM_ESPACIO_GRAY;
        f->componentes = 1;
        return A_OK;
    }
    if (pdf_tipo(cs) == PDF_ARRAY) {
        const char *familia = pdf_nombre(pdf_array_get(cs, 0));
        if (familia && strcmp(familia, "Indexed") == 0)
            return mirar_indexado(d, cs, f, prof, def_cs);
    }
    pthread_once(&puente_func4_once, puente_registrar_func4);
    ColorEspacio *esp = color_espacio_con_defecto(d, cs, pdef);
    if (!esp) {
        // Pattern o un espacio que el módulo de color no dibuja: se queda en
        // gris de un componente, que es el defecto de la especificación.
        f->espacio = IM_ESPACIO_GRAY;
        f->componentes = 1;
        return A_OK;
    }
    f->espacio = espacio_de_color(esp, &f->componentes);
    if (espacio_necesita_color(esp) && f->componentes >= 1 && f->componentes <= 32) {
        const ColorEspacio *ef = espacio_efectivo(esp);
        // ISO 32000-1 §8.9.5.1 Table 90: /Lab sin /Decode usa [0 100 amin amax bmin bmax].
        if (ef && ef->tipo == CE_LAB && !pdf_dict_get(obj, "Decode")) {
            puente_decode[prof][0] = 0.0;
            puente_decode[prof][1] = 100.0;
            puente_decode[prof][2] = ef->rango[0];
            puente_decode[prof][3] = ef->rango[1];
            puente_decode[prof][4] = ef->rango[2];
            puente_decode[prof][5] = ef->rango[3];
            f->decodifica = puente_decode[prof];
            f->n_decodifica = 6;
        }
        if (!adjuntar_color(f, esp, 0)) color_espacio_libre(esp);
    } else {
        color_espacio_libre(esp);
    }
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

static const PdfObj *parms_de_obj(const PdfObj *dic, int i) {
    const PdfObj *p = pdf_dict_get(dic, "DecodeParms");
    if (!p) p = pdf_dict_get(dic, "DP");
    if (!p) return NULL;
    if (pdf_tipo(p) == PDF_ARRAY) return pdf_array_get(p, i);
    return i == 0 ? p : NULL;
}

static int filtro_ya_decodificado(const char *n) {
    return strcmp(n, "FlateDecode") == 0 || strcmp(n, "Fl") == 0 ||
           strcmp(n, "ASCIIHexDecode") == 0 || strcmp(n, "AHx") == 0 ||
           strcmp(n, "ASCII85Decode") == 0 || strcmp(n, "A85") == 0 ||
           strcmp(n, "RunLengthDecode") == 0 || strcmp(n, "RL") == 0 ||
           strcmp(n, "LZWDecode") == 0 || strcmp(n, "LZW") == 0 ||
           strcmp(n, "CCITTFaxDecode") == 0 || strcmp(n, "CCF") == 0;
}

static ImFiltro filtro_pendiente(const char *n) {
    if (strcmp(n, "DCTDecode") == 0 || strcmp(n, "DCT") == 0) return IM_FILTRO_DCT;
    if (strcmp(n, "JPXDecode") == 0) return IM_FILTRO_JPX;
    return IM_FILTRO_OTRO;
}

// Localiza el primer filtro pendiente; si es /JBIG2Decode devuelve su flujo
// /JBIG2Globals (en /DecodeParms o /DP, simple o array paralelo a /Filter).
static const PdfObj *jbig2_globals_de(const PdfObj *obj, int *es_jbig2) {
    if (es_jbig2) *es_jbig2 = 0;
    const PdfObj *fs = pdf_dict_get(obj, "Filter");
    if (!fs) return NULL;
    int total = pdf_tipo(fs) == PDF_ARRAY ? pdf_array_len(fs) : 1;
    if (total > 8) total = 8;  // pdf.c decodifica hasta 8 filtros
    for (int i = 0; i < total; i++) {
        const PdfObj *e = pdf_tipo(fs) == PDF_ARRAY ? pdf_array_get(fs, i) : fs;
        const char *n = pdf_nombre(e);
        if (!n) continue;
        if (i == 0 && strcmp(n, "Crypt") == 0) continue;
        if (filtro_ya_decodificado(n)) continue;
        if (strcmp(n, "JBIG2Decode") != 0) return NULL;
        if (es_jbig2) *es_jbig2 = 1;
        const PdfObj *parms = parms_de_obj(obj, i);
        if (!parms || pdf_tipo(parms) != PDF_DICT) return NULL;
        const PdfObj *glob = pdf_dict_get(parms, "JBIG2Globals");
        return (glob && pdf_tipo(glob) == PDF_STREAM) ? glob : NULL;
    }
    return NULL;
}

// pdf_stream corta en el primer filtro que no entiende (o tras 8 filtros): los
// anteriores ya se decodificaron y los que quedan (él y los siguientes) se
// declaran aquí para que imagen.c no vuelva a decodificar los primeros.
static void mirar_filtros(const PdfObj *obj, FuenteImagen *f) {
    const PdfObj *fs = pdf_dict_get(obj, "Filter");
    if (!fs) return;
    int total = pdf_tipo(fs) == PDF_ARRAY ? pdf_array_len(fs) : 1;
    int pendiente = 0;
    for (int i = 0; i < total; i++) {
        const PdfObj *e = pdf_tipo(fs) == PDF_ARRAY ? pdf_array_get(fs, i) : fs;
        const char *n = pdf_nombre(e);
        if (!n) continue;  // pdf_stream salta los elementos que no son nombres
        if (i >= 8) pendiente = 1;
        if (!pendiente && i == 0 && strcmp(n, "Crypt") == 0) continue;
        if (!pendiente && filtro_ya_decodificado(n)) continue;
        pendiente = 1;
        if (f->n_filtros < 4) f->filtros[f->n_filtros++] = filtro_pendiente(n);
    }
}

static int objeto_en_pila(const PdfObj *obj, int prof) {
    for (int i = 0; i <= prof && i < PUENTE_PROFUNDIDAD; i++)
        if (puente_pila[i] == obj) return 1;
    return 0;
}

enum {
    PUENTE_MODO_NORMAL = 0,
    PUENTE_MODO_SMASK = 1,
    PUENTE_MODO_MASCARA_DURA = 2,
};

static AEstado imagen_fuente_int(PdfDoc *d, const PdfObj *obj, FuenteImagen *f,
                                 int permitir_mascaras, int modo,
                                 const PdfObj *const def_cs[3]);

static void mirar_matte(const PdfObj *sm, FuenteImagen *hijo, int prof) {
    const PdfObj *mt = pdf_dict_get(sm, "Matte");
    if (!mt || pdf_tipo(mt) != PDF_ARRAY) return;
    int largo = pdf_array_len(mt);
    if (largo <= 0) return;
    if (largo > PUENTE_DECODE) largo = PUENTE_DECODE;
    int k = 0;
    while (k < largo) {
        const PdfObj *e = pdf_array_get(mt, k);
        if (pdf_tipo(e) != PDF_NUM) break;
        puente_matte[prof][k] = (float)pdf_num(e, 0.0);
        k++;
    }
    if (k > 0) {
        hijo->matte = puente_matte[prof];
        hijo->n_matte = k;
    }
}

static void mirar_dct_colortransform(const PdfObj *obj, FuenteImagen *f) {
    const PdfObj *fs = pdf_dict_get(obj, "Filter");
    if (!fs) return;
    int total = pdf_tipo(fs) == PDF_ARRAY ? pdf_array_len(fs) : 1;
    for (int i = 0; i < total; i++) {
        const PdfObj *e = pdf_tipo(fs) == PDF_ARRAY ? pdf_array_get(fs, i) : fs;
        const char *n = pdf_nombre(e);
        if (!n) continue;
        if (strcmp(n, "DCTDecode") == 0 || strcmp(n, "DCT") == 0) {
            const PdfObj *parms = parms_de_obj(obj, i);
            if (parms && pdf_tipo(parms) == PDF_DICT) {
                const PdfObj *ct = pdf_dict_get(parms, "ColorTransform");
                if (ct && pdf_tipo(ct) == PDF_NUM) {
                    int v = (int)pdf_num(ct, -1.0);
                    if (v == 0) f->dct_color_transform = 1;
                    else if (v == 1) f->dct_color_transform = 2;
                }
            }
            return;
        }
    }
}

// /SMask suave: se rellena en la ranura de al lado, sin máscaras anidadas
// (ISO 32000-1 §8.9.5 Table 89).
static void mirar_smask(PdfDoc *d, const PdfObj *obj, FuenteImagen *f, int prof) {
    const PdfObj *sm = pdf_dict_get(obj, "SMask");
    if (!sm || prof + 1 >= PUENTE_PROFUNDIDAD) return;
    sm = pdf_resolver(d, sm);
    if (!sm || objeto_en_pila(sm, prof)) return;
    FuenteImagen *hijo = &puente_smask[prof + 1];
    memset(hijo, 0, sizeof *hijo);
    int antes = puente_profundidad;
    puente_profundidad = prof + 1;
    AEstado e = imagen_fuente_int(d, sm, hijo, 0, PUENTE_MODO_SMASK, NULL);
    puente_profundidad = antes;
    if (e == A_OK) {
        hijo->mascara = 0;
        hijo->indexed = 0;
        hijo->n_entradas = 0;
        hijo->paleta = NULL;
        hijo->n_paleta = 0;
        hijo->smask = NULL;
        hijo->mascara_dura = NULL;
        hijo->clave_color = NULL;
        hijo->n_clave_color = 0;
        if (hijo->n_decodifica > 2 * hijo->componentes)
            hijo->n_decodifica = 2 * hijo->componentes;
        mirar_matte(sm, hijo, prof + 1);
        f->smask = hijo;
    } else {
        memset(hijo, 0, sizeof *hijo);
    }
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

// /Mask, que es una cosa u otra: clave de color (array) o máscara de imagen
// (flujo). Por ISO 32000-1 §8.9.6.4 una máscara explícita lleva /ImageMask true
// y NO declara /ColorSpace (esténcil: 0 pinta, 1 oculta). Si un PDF real pone
// en /Mask un flujo con /ColorSpace (p.ej. /DeviceGray 1-bit) y sin /ImageMask
// true, se trata como máscara suave (0 transparente, 1 opaco) al igual que
// Poppler/PDF.js, siempre que la imagen no tenga ya /SMask.
static void mirar_mask(PdfDoc *d, const PdfObj *obj, FuenteImagen *f, int prof) {
    const PdfObj *mask = pdf_dict_get(obj, "Mask");
    if (!mask) return;
    if (pdf_tipo(mask) == PDF_ARRAY) {
        mirar_clave_color(mask, f, prof);
        return;
    }
    if (pdf_tipo(mask) != PDF_STREAM || prof + 1 >= PUENTE_PROFUNDIDAD) return;
    mask = pdf_resolver(d, mask);
    if (!mask || objeto_en_pila(mask, prof)) return;

    int es_im_mask = pdf_bool(pdf_dict_get(mask, "ImageMask"), 0);
    int tiene_cs = pdf_dict_get(mask, "ColorSpace") != NULL;
    if (!es_im_mask && tiene_cs && !f->smask) {
        // ponytail: compatibilidad con PDFs que ponen una máscara gris suave en /Mask
        // con /ColorSpace en vez de /SMask; si alguna vez aparece un PDF con /ColorSpace
        // en /Mask pero polaridad de esténcil, habría que revisar heurística por productor.
        FuenteImagen *hijo = &puente_smask[prof + 1];
        memset(hijo, 0, sizeof *hijo);
        int antes = puente_profundidad;
        puente_profundidad = prof + 1;
        AEstado e = imagen_fuente_int(d, mask, hijo, 0, PUENTE_MODO_SMASK, NULL);
        puente_profundidad = antes;
        if (e != A_OK) {
            memset(hijo, 0, sizeof *hijo);
            return;
        }
        hijo->mascara = 0;
        hijo->indexed = 0;
        hijo->n_entradas = 0;
        hijo->paleta = NULL;
        hijo->n_paleta = 0;
        hijo->smask = NULL;
        hijo->mascara_dura = NULL;
        hijo->clave_color = NULL;
        hijo->n_clave_color = 0;
        if (hijo->n_decodifica > 2 * hijo->componentes)
            hijo->n_decodifica = 2 * hijo->componentes;
        f->smask = hijo;
        return;
    }

    FuenteImagen *hijo = &puente_mascara[prof + 1];
    memset(hijo, 0, sizeof *hijo);
    int antes = puente_profundidad;
    puente_profundidad = prof + 1;
    AEstado e = imagen_fuente_int(d, mask, hijo, 0, PUENTE_MODO_MASCARA_DURA, NULL);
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
    hijo->smask = NULL;
    hijo->mascara_dura = NULL;
    hijo->clave_color = NULL;
    hijo->n_clave_color = 0;
    if (hijo->n_decodifica > 2) hijo->n_decodifica = 2;
    if (hijo->relleno.a == 0.f) hijo->relleno = (Color){0.f, 0.f, 0.f, 1.f};
    f->mascara_dura = hijo;
}

static AEstado imagen_fuente_int(PdfDoc *d, const PdfObj *obj, FuenteImagen *f,
                                 int permitir_mascaras, int modo,
                                 const PdfObj *const def_cs[3]) {
    if (!d || !obj || !f) return A_ERR_FORMATO;
    memset(f, 0, sizeof *f);
    int prof = puente_profundidad;
    obj = pdf_resolver(d, obj);
    if (!obj || pdf_tipo(obj) != PDF_STREAM) return A_ERR_FORMATO;

    int64_t v = 0;
    if (!leer_entero(pdf_dict_get(obj, "Width"), &v) || v <= 0) return A_ERR_FORMATO;
    if (v > INT32_MAX) return A_ERR_LIMITE;
    f->ancho = v;
    // Height es el de la muestra, no el tamaño dibujado: una imagen de 1 px
    // de alto puede ocupar menos de un píxel en el lienzo y no se descarta.
    if (!leer_entero(pdf_dict_get(obj, "Height"), &v) || v <= 0) return A_ERR_FORMATO;
    if (v > INT32_MAX) return A_ERR_LIMITE;
    f->alto = v;

    if (modo == PUENTE_MODO_SMASK) {
        // ISO 32000-1 §11.6.5.3: máscara suave de 1 canal gris (1-16 bpc, 0=transparente,
        // 1=opaco). Ignora un /ImageMask true espurio para no invertir la polaridad.
        f->mascara = 0;
        const PdfObj *bo = pdf_dict_get(obj, "BitsPerComponent");
        if (bo) {
            if (!leer_entero(bo, &v) || v < 1) return A_ERR_FORMATO;
            if (v > 16) return A_ERR_LIMITE;
            f->bpc = (int)v;
        } else if (pdf_bool(pdf_dict_get(obj, "ImageMask"), 0)) {
            f->bpc = 1;
        } else {
            f->bpc = 8;
        }
        f->componentes = 1;
        f->espacio = IM_ESPACIO_GRAY;
    } else {
        f->mascara = (modo == PUENTE_MODO_MASCARA_DURA) ||
                     pdf_bool(pdf_dict_get(obj, "ImageMask"), 0) ? 1 : 0;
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
            AEstado e = mirar_color(d, obj, f, prof, def_cs);
            if (e != A_OK) return e;
        }
    }

    mirar_decode(obj, f, prof);
    mirar_filtros(obj, f);
    mirar_dct_colortransform(obj, f);
    f->predictor = 1;  // pdf_stream ya aplicó el /Predictor

    size_t n = 0;
    uint8_t *datos = pdf_stream(obj, &n);
    if (!datos) {
        if (f->color_liberar_fn) f->color_liberar_fn(f->color_ctx);
        f->color_convertir_fn = NULL;
        f->color_liberar_fn = NULL;
        f->color_ctx = NULL;
        return A_ERR_FORMATO;
    }

    int es_jbig2 = 0;
    const PdfObj *jbig2_glob = jbig2_globals_de(obj, &es_jbig2);
    if (es_jbig2) {
        size_t ng = 0;
        uint8_t *glob = NULL;
        if (jbig2_glob) {
            glob = pdf_stream(jbig2_glob, &ng);
            if (!glob) {
                free(datos);
                if (f->color_liberar_fn) f->color_liberar_fn(f->color_ctx);
                f->color_convertir_fn = NULL;
                f->color_liberar_fn = NULL;
                f->color_ctx = NULL;
                return A_ERR_FORMATO;
            }
        }
        uint8_t *dec = NULL;
        int jw = 0, jh = 0, jstride = 0;
        AEstado je = jbig2_decodificar(datos, n, glob, ng, &dec, &jw, &jh, &jstride);
        free(glob);
        free(datos);
        if (je != A_OK || !dec || jw <= 0 || jh <= 0 || jstride <= 0) {
            free(dec);
            if (f->color_liberar_fn) f->color_liberar_fn(f->color_ctx);
            f->color_convertir_fn = NULL;
            f->color_liberar_fn = NULL;
            f->color_ctx = NULL;
            return je != A_OK ? je : A_ERR_FORMATO;
        }
        size_t total_jb = (size_t)jstride * (size_t)jh;
        // T.88 usa 1 = negro; PDF /DeviceGray y /ImageMask con /Decode [0 1] esperan 0 = negro.
        for (size_t k = 0; k < total_jb; k++) dec[k] ^= 0xFFu;
        datos = dec;
        n = total_jb;
        f->bpc = 1;
        f->ancho = jw;
        f->alto = jh;
        if (f->n_filtros > 0) {
            for (int k = 1; k < f->n_filtros; k++) f->filtros[k - 1] = f->filtros[k];
            f->n_filtros--;
        }
    }

    if (f->n_filtros > 0 && f->filtros[0] == IM_FILTRO_JPX) {
        uint8_t *dec = NULL;
        int jw = 0, jh = 0, jcomp = 0;
        // ISO 32000-1 §8.9.5 / §7.4.9: si el diccionario PDF ya declara /Indexed,
        // no expandir la paleta interna JP2 (pclr); conservar los índices crudos
        // 0..(2^bpc - 1) para indexar la paleta del PDF.
        int era_indexed = !f->mascara && f->indexed;
        int orig_bpc = f->bpc;
        AEstado je = era_indexed
                         ? jpx_decodificar_crudo(datos, n, &dec, &jw, &jh, &jcomp)
                         : jpx_decodificar(datos, n, &dec, &jw, &jh, &jcomp);
        free(datos);
        if (je != A_OK || !dec || jw <= 0 || jh <= 0 ||
            (jcomp != 1 && jcomp != 3 && jcomp != 4)) {
            free(dec);
            if (f->color_liberar_fn) f->color_liberar_fn(f->color_ctx);
            f->color_convertir_fn = NULL;
            f->color_liberar_fn = NULL;
            f->color_ctx = NULL;
            return je != A_OK ? je : A_ERR_FORMATO;
        }
        datos = dec;
        n = (size_t)jw * (size_t)jh * (size_t)jcomp;
        f->bpc = 8;
        f->ancho = jw;
        f->alto = jh;
        if (!f->mascara) {
            int tiene_cs = pdf_dict_get(obj, "ColorSpace") != NULL;
            if (!tiene_cs) {
                f->componentes = jcomp;
                f->espacio = espacio_por_componentes(jcomp);
            } else if (f->indexed) {
                if (jcomp != 1) {
                    f->indexed = 0;
                    f->paleta = NULL;
                    f->n_paleta = 0;
                    f->n_entradas = 0;
                    if (f->color_liberar_fn) f->color_liberar_fn(f->color_ctx);
                    f->color_convertir_fn = NULL;
                    f->color_liberar_fn = NULL;
                    f->color_ctx = NULL;
                    f->componentes = jcomp;
                    f->espacio = espacio_por_componentes(jcomp);
                } else if (orig_bpc >= 1 && orig_bpc < 8 && f->decodifica &&
                           f->n_decodifica >= 2) {
                    double max_idx = (double)((1u << orig_bpc) - 1u);
                    if (f->decodifica[0] == 0.0 && f->decodifica[1] == max_idx) {
                        f->decodifica = NULL;
                        f->n_decodifica = 0;
                    }
                }
            } else if (f->componentes != jcomp) {
                if (f->color_liberar_fn) f->color_liberar_fn(f->color_ctx);
                f->color_convertir_fn = NULL;
                f->color_liberar_fn = NULL;
                f->color_ctx = NULL;
                f->componentes = jcomp;
                f->espacio = espacio_por_componentes(jcomp);
            }
        }
        for (int k = 1; k < f->n_filtros; k++) f->filtros[k - 1] = f->filtros[k];
        f->n_filtros--;
    }

    f->datos = datos;
    f->n_datos = n;

    if (permitir_mascaras) {
        if (prof < PUENTE_PROFUNDIDAD) puente_pila[prof] = obj;
        mirar_smask(d, obj, f, prof);
        // ISO 32000-1 Tabla 89 / §11.6.5.3: si /SMask está presente, ignora /Mask.
        if (!f->smask) mirar_mask(d, obj, f, prof);
        if (prof < PUENTE_PROFUNDIDAD) puente_pila[prof] = NULL;
    }
    return A_OK;
}

AEstado pdf_imagen_fuente_def(PdfDoc *d, const PdfObj *obj, FuenteImagen *f,
                              const PdfObj *const def_cs[3]) {
    return imagen_fuente_int(d, obj, f, 1, PUENTE_MODO_NORMAL, def_cs);
}

AEstado pdf_imagen_fuente(PdfDoc *d, const PdfObj *obj, FuenteImagen *f) {
    return pdf_imagen_fuente_def(d, obj, f, NULL);
}
