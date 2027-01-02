// Adaptador de Anacleto para la arena. Protocolo: ver ../comun.h.
//
//   anacleto FICHERO.pdf LADO_PX PREFIJO PAGINA [PAGINA...]
//
// Abre el documento una vez, construye el índice del árbol de páginas y, por
// cada página pedida, la localiza, dibuja su contenido en un lienzo del tamaño
// pedido (lado mayor a LADO_PX) y guarda PREFIJO_pN.ppm.
//
// El evento `pagina` lleva el tiempo de localizar y dibujar; el volcado del PPM
// va después y queda fuera de la medición, como en los demás adaptadores.
//
// La matriz inicial del dispositivo lleva el espacio de usuario del PDF al de
// píxeles: recorta la caja visible, aplica /UserUnit una sola vez, gira según
// /Rotate y voltea la y (el PDF crece hacia arriba; el lienzo, hacia abajo).
//
// El índice de arbol.h es la vía para documentos con muchísimas páginas: su
// árbol puede ser una cadena degenerada de 1 M de niveles, y tras un único
// recorrido pedir la página n es O(1) (12 bytes por página en el índice). Si el
// índice no se puede construir, se usa pdf_pagina, que recorre el árbol desde
// la raíz en cada petición. El dibujo necesita un PdfPagina (contenido y
// recursos), que el índice no da, así que con él se abre la página aparte.
//
// Respeta SIGTERM (y SIGINT): sale con 128+señal (143 con SIGTERM, 130 con
// SIGINT) sin dejar ficheros temporales a medias.

// Macros de características antes de cualquier cabecera del sistema: con
// -std=c11 estricto, glibc esconde clock_gettime (comun.h) y sigaction, salvo
// que se pidan; en macOS las expone _DARWIN_C_SOURCE. Se respeta lo que ya
// venga definido, como hace ppm.c.
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <signal.h>

// comun.h y anacleto.h definen cada uno un ahora(). Se incluye primero comun.h
// y se renombra el de anacleto.h para que no choquen; el que usa el adaptador es
// el del protocolo. La ruta es relativa al fichero para no depender de que el
// compilador reciba -I medir/adaptadores.
#include "../comun.h"
#define ahora ahora_anacleto
#include "anacleto.h"
#undef ahora

// contenido.h y raster.h definen cada uno Ruta y ReglaRelleno. Se incluye
// primero contenido.h con los nombres renombrados (lo mismo que hace
// dispositivo.c), después raster.h con los suyos.
#define Ruta RutaContenido
#define ReglaRelleno ReglaRellenoContenido
#include "contenido.h"
#undef ReglaRelleno
#undef Ruta

#include "raster.h"

#include "arbol.h"
#include "hilos.h"
#include "pdf.h"
#include "perfil.h"
#include "ppm.h"

#include "dispositivo.h"

static volatile sig_atomic_t senal_recibida = 0;

static void al_recibir_senal(int s) { senal_recibida = s; }

static int instalar_senales(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = al_recibir_senal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // sin SA_RESTART: que las esperas largas se enteren
    if (sigaction(SIGTERM, &sa, NULL) != 0) return -1;
    if (sigaction(SIGINT, &sa, NULL) != 0) return -1;
    return 0;
}

// Código de salida pedido: 128+señal (143 con SIGTERM, 130 con SIGINT).
static int codigo_senal(void) {
    return 128 + (senal_recibida ? (int)senal_recibida : SIGTERM);
}

static const char *mensaje_estado(AEstado e) {
    switch (e) {
        case A_OK: return "sin error";
        case A_ERR_FORMATO: return "el PDF no sigue la especificación";
        case A_ERR_MEMORIA: return "sin memoria";
        case A_ERR_IO: return "no se pudo leer el fichero";
        case A_ERR_LIMITE: return "el documento pide más de lo que se puede dar";
        case A_ERR_PAGINA: return "la página no se pudo abrir";
    }
    return "error desconocido";
}

// Matriz del espacio de usuario del PDF al de píxeles del lienzo.
//
// `caja` es la caja visible en puntos (ya con /UserUnit), `escala` el factor de
// píxeles por punto del lado mayor y `userunit` el /UserUnit: el contenido viene
// en unidades de usuario, así que se vuelve a meter en la escala. Con la
// rotación de /Rotate (giro horario de la página al mostrarla) la caja se lleva
// a [0, ancho]×[0, alto] del lienzo, con la y volteada.
static Matriz matriz_pagina(Rect caja, int rotacion, double escala, double userunit) {
    double k = escala * userunit;
    switch (rotacion) {
        case 90:
            // La orilla izquierda de la página pasa a ser la de arriba.
            return (Matriz){0, k, k, 0, -caja.y0 * escala, -caja.x0 * escala};
        case 180:
            // Media vuelta: la esquina inferior izquierda acaba arriba a la derecha.
            return (Matriz){-k, 0, 0, k, caja.x1 * escala, -caja.y0 * escala};
        case 270:
            // 270 en horario es 90 en antihorario: la orilla derecha va arriba.
            return (Matriz){0, -k, -k, 0, caja.y1 * escala, caja.x1 * escala};
        default:
            return (Matriz){k, 0, 0, -k, -caja.x0 * escala, caja.y1 * escala};
    }
}

// Tamaño del lienzo: el lado mayor cae exacto en `lado` y el menor se redondea
// hacia arriba. Es lo que hace el lector de referencia del arnés de dibujo
// (MuPDF redondea la caja transformada hacia fuera: suelo del origen y techo del
// extremo): una página A0 (2384×3370 pt) a 300 px tiene el lado menor en
// 212,225…, que MuPDF sube a 213. encajar() de comun.h redondea al más cercano y
// daría 212, y el arnés compara el tamaño exacto y lo marca como distinto.
//
// El lado mayor se fija a `lado` en vez de redondearlo: así un error de coma
// flotante no lo sube a LADO+1. Con el origen de la caja en (0,0) (todas las
// cajas de la arena) el techo del extremo basta; MuPDF incluiría además la parte
// fraccionaria del origen, que aquí no se replica porque la matriz de la página
// ya lleva la caja a (0,0).
static void dimensiones_lienzo(double w, double h, int lado, int *wpx, int *hpx) {
    if (w >= h) {
        *wpx = lado;
        *hpx = (int)ceil((double)lado * h / w - 1e-9);
    } else {
        *hpx = lado;
        *wpx = (int)ceil((double)lado * w / h - 1e-9);
    }
    if (*wpx < 1) *wpx = 1;
    if (*hpx < 1) *hpx = 1;
}

static int rect_de_array_pdf(const PdfObj *o, Rect *out) {
    if (!o || pdf_tipo(o) != PDF_ARRAY || pdf_array_len(o) < 4) return 0;
    double v[4];
    for (int i = 0; i < 4; i++) {
        const PdfObj *x = pdf_array_get(o, i);
        if (!x || pdf_tipo(x) != PDF_NUM) return 0;
        v[i] = pdf_num(x, NAN);
        if (!isfinite(v[i])) return 0;
    }
    *out = (Rect){fmin(v[0], v[2]), fmin(v[1], v[3]), fmax(v[0], v[2]), fmax(v[1], v[3])};
    return out->x1 > out->x0 && out->y1 > out->y0;
}

static Matriz matriz_de_array_pdf(const PdfObj *o) {
    if (!o || pdf_tipo(o) != PDF_ARRAY || pdf_array_len(o) < 6) return matriz_identidad();
    double v[6];
    for (int i = 0; i < 6; i++) {
        const PdfObj *x = pdf_array_get(o, i);
        if (!x || pdf_tipo(x) != PDF_NUM) return matriz_identidad();
        v[i] = pdf_num(x, NAN);
        if (!isfinite(v[i])) return matriz_identidad();
    }
    return (Matriz){v[0], v[1], v[2], v[3], v[4], v[5]};
}

// Estado mínimo de /OCProperties /D, cargado solo si una anotación tiene /OC.
typedef struct {
    int cargado, base_off;
    const PdfObj **ocultos;
    int n_ocultos, cap_ocultos;
    const PdfObj **visibles;
    int n_visibles, cap_visibles;
} OcgAnot;

static int ocg_en_lista(const PdfObj *const *lista, int n, const PdfObj *o) {
    for (int i = 0; i < n; i++)
        if (lista[i] == o) return 1;
    return 0;
}

static void ocg_agregar(const PdfObj ***lista, int *n, int *cap, const PdfObj *o) {
    if (!o || ocg_en_lista(*lista, *n, o)) return;
    if (*n == *cap) {
        int ncap = *cap ? *cap * 2 : 8;
        const PdfObj **nl = a_realloc((void *)*lista, (size_t)ncap * sizeof *nl);
        if (!nl) return;
        *lista = nl;
        *cap = ncap;
    }
    (*lista)[(*n)++] = o;
}

static void ocg_anot_cargar(OcgAnot *oc, const PdfDoc *doc) {
    if (oc->cargado) return;
    oc->cargado = 1;
    const PdfObj *ocp = pdf_dict_get(pdf_catalogo(doc), "OCProperties");
    const PdfObj *d = ocp ? pdf_dict_get(ocp, "D") : NULL;
    if (!d) return;
    const char *base = pdf_nombre(pdf_dict_get(d, "BaseState"));
    oc->base_off = base && strcmp(base, "OFF") == 0;
    const PdfObj *off = pdf_dict_get(d, "OFF");
    if (off && pdf_tipo(off) == PDF_ARRAY)
        for (int i = 0, n = pdf_array_len(off); i < n; i++)
            ocg_agregar(&oc->ocultos, &oc->n_ocultos, &oc->cap_ocultos,
                        pdf_resolver(doc, pdf_array_get(off, i)));
    const PdfObj *on = pdf_dict_get(d, "ON");
    if (on && pdf_tipo(on) == PDF_ARRAY)
        for (int i = 0, n = pdf_array_len(on); i < n; i++)
            ocg_agregar(&oc->visibles, &oc->n_visibles, &oc->cap_visibles,
                        pdf_resolver(doc, pdf_array_get(on, i)));
}

static int ocg_anot_oculto(const OcgAnot *oc, const PdfObj *o) {
    if (!o) return 0;
    if (ocg_en_lista(oc->ocultos, oc->n_ocultos, o)) return 1;
    if (oc->base_off) return !ocg_en_lista(oc->visibles, oc->n_visibles, o);
    return 0;
}

static int ocmd_anot_politica(const char *p, int n_on, int n_off) {
    if (n_on == 0 && n_off == 0) return 0;
    if (p && strcmp(p, "AllOn") == 0) return n_off != 0;
    if (p && strcmp(p, "AnyOff") == 0) return n_off == 0;
    if (p && strcmp(p, "AllOff") == 0) return n_on != 0;
    return n_on == 0;  // /AnyOn por defecto
}

static int ve_anot_visible(const OcgAnot *oc, const PdfDoc *doc, const PdfObj *o, int prof,
                           const PdfObj *pila[33], int *visitas) {
    if (!o || prof > 32 || !visitas || *visitas >= 4096) return -1;
    o = pdf_resolver(doc, o);
    if (!o) return -1;
    for (int i = 0; i < prof; i++)
        if (pila[i] == o) return -1;
    (*visitas)++;
    int t = pdf_tipo(o);
    if (t == PDF_DICT) return !ocg_anot_oculto(oc, o);
    if (t != PDF_ARRAY) return -1;
    int n = pdf_array_len(o);
    if (n < 1) return -1;
    const char *op = pdf_nombre(pdf_array_get(o, 0));
    if (!op) return -1;
    pila[prof] = o;
    if (strcmp(op, "And") == 0) {
        int visto = 0, res = 1;
        for (int i = 1; i < n; i++) {
            int v = ve_anot_visible(oc, doc, pdf_array_get(o, i), prof + 1, pila, visitas);
            if (v < 0) continue;
            visto = 1;
            if (!v) res = 0;
        }
        return visto ? res : -1;
    }
    if (strcmp(op, "Or") == 0) {
        int visto = 0, res = 0;
        for (int i = 1; i < n; i++) {
            int v = ve_anot_visible(oc, doc, pdf_array_get(o, i), prof + 1, pila, visitas);
            if (v < 0) continue;
            visto = 1;
            if (v) res = 1;
        }
        return visto ? res : -1;
    }
    if (strcmp(op, "Not") == 0 && n >= 2) {
        int v = ve_anot_visible(oc, doc, pdf_array_get(o, 1), prof + 1, pila, visitas);
        return v < 0 ? -1 : !v;
    }
    return -1;
}

static int oc_anot_oculto(OcgAnot *oc, const PdfDoc *doc, const PdfObj *o) {
    o = pdf_resolver(doc, o);
    if (!o) return 0;
    ocg_anot_cargar(oc, doc);
    const PdfObj *ve = pdf_dict_get(o, "VE");
    if (ve && pdf_tipo(ve) == PDF_ARRAY) {
        const PdfObj *pila[33];
        int visitas = 0;
        return ve_anot_visible(oc, doc, ve, 0, pila, &visitas) == 0;
    }
    const PdfObj *ocgs = pdf_dict_get(o, "OCGs");
    if (ocgs) {
        const char *pol = pdf_nombre(pdf_dict_get(o, "P"));
        int n_on = 0, n_off = 0;
        if (pdf_tipo(ocgs) == PDF_ARRAY) {
            for (int i = 0, n = pdf_array_len(ocgs); i < n; i++) {
                const PdfObj *g = pdf_resolver(doc, pdf_array_get(ocgs, i));
                if (!g || pdf_tipo(g) != PDF_DICT) continue;
                if (ocg_anot_oculto(oc, g)) n_off++;
                else n_on++;
            }
            return ocmd_anot_politica(pol, n_on, n_off);
        }
        if (pdf_tipo(ocgs) == PDF_DICT) {
            if (ocg_anot_oculto(oc, ocgs)) n_off = 1;
            else n_on = 1;
            return ocmd_anot_politica(pol, n_on, n_off);
        }
        return 0;
    }
    return ocg_anot_oculto(oc, o);
}

// Dibuja las apariencias normales (/AP /N) de /Annots aplicando el
// Algoritmo 8.1 de ISO 32000-1 §12.5.5 (/BBox·/Matrix -> /Rect).
static void dibujar_anotaciones(PdfDoc *doc, const PdfObj *pag_dict, Dispositivo *disp) {
    if (!doc || !pag_dict || !disp) return;
    const PdfObj *annots = pdf_dict_get(pag_dict, "Annots");
    if (!annots || pdf_tipo(annots) != PDF_ARRAY) return;
    int n_ann = pdf_array_len(annots);
    if (n_ann <= 0) return;
    if (n_ann > 32768) n_ann = 32768;

    OcgAnot ocg;
    memset(&ocg, 0, sizeof ocg);
    for (int i = 0; i < n_ann; i++) {
        if (senal_recibida) break;
        const PdfObj *annot = pdf_array_get(annots, i);
        if (!annot || pdf_tipo(annot) != PDF_DICT) continue;
        double f_num = pdf_num(pdf_dict_get(annot, "F"), 0.0);
        uint32_t f_bits = (isfinite(f_num) && f_num >= 0.0 && f_num <= 4294967295.0)
                              ? (uint32_t)f_num
                              : 0u;
        if (f_bits & (2u | 32u)) continue;  // Hidden (2) o NoView (32)
        const PdfObj *oc = pdf_dict_get(annot, "OC");
        if (oc && oc_anot_oculto(&ocg, doc, oc)) continue;

        const PdfObj *ap_dict = pdf_dict_get(annot, "AP");
        if (!ap_dict || pdf_tipo(ap_dict) != PDF_DICT) continue;
        const PdfObj *n_obj = pdf_dict_get(ap_dict, "N");
        if (!n_obj) continue;
        const PdfObj *ap = NULL;
        if (pdf_tipo(n_obj) == PDF_STREAM) {
            ap = n_obj;
        } else if (pdf_tipo(n_obj) == PDF_DICT) {
            const char *as = pdf_nombre(pdf_dict_get(annot, "AS"));
            if (as) ap = pdf_dict_get(n_obj, as);
            if (!ap || pdf_tipo(ap) != PDF_STREAM) {
                const char *v = pdf_nombre(pdf_dict_get(annot, "V"));
                if (v) ap = pdf_dict_get(n_obj, v);
            }
            if (!ap || pdf_tipo(ap) != PDF_STREAM) continue;
        } else {
            continue;
        }
        const PdfObj *ap_oc = pdf_dict_get(ap, "OC");
        if (ap_oc && oc_anot_oculto(&ocg, doc, ap_oc)) continue;

        const PdfObj *ca_obj = pdf_dict_get(annot, "CA");
        double annot_ca = 1.0;
        if (ca_obj && pdf_tipo(ca_obj) == PDF_NUM) {
            double v = pdf_num(ca_obj, 1.0);
            if (isfinite(v)) {
                if (v < 0.0) annot_ca = 0.0;
                else if (v > 1.0) annot_ca = 1.0;
                else annot_ca = v;
            }
        }
        if (annot_ca <= 0.0) continue;

        Rect r, bbox;
        if (!rect_de_array_pdf(pdf_dict_get(annot, "Rect"), &r)) continue;
        if (!rect_de_array_pdf(pdf_dict_get(ap, "BBox"), &bbox)) continue;
        Matriz fm = matriz_de_array_pdf(pdf_dict_get(ap, "Matrix"));
        Punto esq[4] = {{bbox.x0, bbox.y0}, {bbox.x1, bbox.y0},
                        {bbox.x1, bbox.y1}, {bbox.x0, bbox.y1}};
        Rect tb = rect_vacio();
        for (int k = 0; k < 4; k++) {
            Punto pt = matriz_aplica(fm, esq[k]);
            tb = rect_union(tb, (Rect){pt.x, pt.y, pt.x, pt.y});
        }
        if (rect_vacio_p(tb) || !isfinite(tb.x0) || !isfinite(tb.y0) ||
            !isfinite(tb.x1) || !isfinite(tb.y1) ||
            !(tb.x1 > tb.x0 && tb.y1 > tb.y0))
            continue;

        double sx = (r.x1 - r.x0) / (tb.x1 - tb.x0);
        double sy = (r.y1 - r.y0) / (tb.y1 - tb.y0);
        Matriz A = {sx, 0.0, 0.0, sy, r.x0 - tb.x0 * sx, r.y0 - tb.y0 * sy};
        Matriz M = matriz_mul(fm, A);
        if (!isfinite(M.a) || !isfinite(M.b) || !isfinite(M.c) || !isfinite(M.d) ||
            !isfinite(M.e) || !isfinite(M.f))
            continue;

        size_t n_ap = 0;
        uint8_t *ap_bytes = pdf_stream(ap, &n_ap);
        if (!ap_bytes || n_ap == 0) {
            free(ap_bytes);
            continue;
        }

        dispositivo_guardar(disp);
        // ISO 32000-1 §12.5.5: recortar por /Rect en espacio de página y
        // prefijar M cm bbox re W n al flujo /AP aislado para sincronizar la
        // CTM y recortar al /BBox rotado exacto sin que un Q desequilibrado
        // dentro de /AP escape del marco.
        dispositivo_recortar_rect(disp, r);

        // ISO 32000-1 §12.5.6.2: /AP ya incluye su propio /ca y /BM; no volver
        // a aplicar annot /CA ni aislar el flujo salvo que /AP tenga /Group.
        int en_grupo = 0;
        const PdfObj *grp = pdf_dict_get(ap, "Group");
        const char *st = (grp && pdf_tipo(grp) == PDF_DICT)
                             ? pdf_nombre(pdf_dict_get(grp, "S"))
                             : NULL;
        int has_tgrp = (grp && pdf_tipo(grp) == PDF_DICT &&
                        (!st || strcmp(st, "Transparency") == 0));
        if (has_tgrp && disp->grupo_inicio && disp->grupo_fin) {
            const char *grp_bm = pdf_nombre(pdf_dict_get(grp, "BM"));
            Grupo gr;
            memset(&gr, 0, sizeof gr);
            gr.fusion = grp_bm ? grp_bm : "Normal";
            gr.alfa = 1.0;
            gr.caja = r;
            gr.aislado = pdf_bool(pdf_dict_get(grp, "I"), 0);
            gr.knockout = pdf_bool(pdf_dict_get(grp, "K"), 0);
            gr.objeto = ap;
            gr.bbox_local = bbox;
            gr.hay_bbox_local = 1;
            gr.ctm_local = M;
            disp->grupo_inicio(disp, &gr);
            en_grupo = 1;
        }
        char prefijo[256];
        int plen = snprintf(prefijo, sizeof prefijo,
                            "%.10g %.10g %.10g %.10g %.10g %.10g cm "
                            "%.10g %.10g %.10g %.10g re W n\n",
                            M.a, M.b, M.c, M.d, M.e, M.f,
                            bbox.x0, bbox.y0, bbox.x1 - bbox.x0, bbox.y1 - bbox.y0);
        AEstado ae = A_OK;
        if (plen < 0 || (size_t)plen >= sizeof prefijo || (size_t)plen > SIZE_MAX - n_ap) {
            ae = A_ERR_LIMITE;
        } else {
            size_t total = (size_t)plen + n_ap;
            uint8_t *comb = (uint8_t *)malloc(total);
            if (!comb) {
                ae = A_ERR_MEMORIA;
            } else {
                memcpy(comb, prefijo, (size_t)plen);
                memcpy(comb + (size_t)plen, ap_bytes, n_ap);
                ae = contenido_ejecutar_bytes(doc, comb, total, pdf_dict_get(ap, "Resources"),
                                              disp, disp, NULL);
                free(comb);
            }
        }
        if (en_grupo) disp->grupo_fin(disp);
        dispositivo_restaurar(disp);
        free(ap_bytes);
        if (ae == A_ERR_MEMORIA) break;
    }
    free((void *)ocg.ocultos);
    free((void *)ocg.visibles);
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "uso: %s FICHERO.pdf LADO_PX PREFIJO PAGINA [PAGINA...]\n", argv[0]);
        return 2;
    }
    instalar_senales();
    evento_motor("Anacleto", ANACLETO_VERSION);

    const char *fichero = argv[1];
    const char *prefijo = argv[3];
    int lado = atoi(argv[2]);
    if (lado < 1) lado = 1000;
    if (lado > 100000) lado = 100000;  // que un lado absurdo no desborde int

    double t = ahora();
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(fichero, &doc);
    if (e != A_OK || !doc) {
        if (senal_recibida) return codigo_senal();
        evento_error("abrir", 0, e != A_OK ? mensaje_estado(e) : "pdf_abrir no devolvió documento");
        return 1;
    }

    // Índice del árbol: un recorrido que luego hace O(1) cada página. Si falla
    // (formato raro o sin memoria) el documento sigue siendo válido y se cae a
    // pdf_pagina, que recorre el árbol desde la raíz cada vez. El índice entra
    // en el tiempo de apertura: se paga una sola vez y evita un recorrido por
    // página pedida.
    // Si el nodo raíz declara un /Count válido, lo usamos en O(1) para abrir
    // sin recorrer todo el árbol (clave en documentos de 1 M de páginas); cada
    // petición posterior resuelve la página con pdf_pagina (que conserva su
    // propia caché LRU y su índice si hace falta).
    Arbol *arbol = NULL;
    const PdfObj *raiz = pdf_raiz_paginas(doc);
    int n = 0;
    const PdfObj *cuenta_obj = raiz ? pdf_dict_get(raiz, "Count") : NULL;
    double cuenta_d = cuenta_obj ? pdf_num(cuenta_obj, 0.0) : 0.0;
    if (cuenta_d >= 1.0 && cuenta_d <= 2.0e9 && isfinite(cuenta_d)) {
        n = (int)cuenta_d;
    } else {
        if (!raiz) raiz = pdf_catalogo(doc);
        if (raiz && arbol_abrir(doc, raiz, &arbol) == A_OK) {
            n = arbol_paginas(arbol);
        } else {
            arbol = NULL;  // arbol_abrir ya lo deja a NULL y libera lo suyo al fallar
            n = pdf_paginas(doc);
        }
    }
    if (n < 0) n = 0;
    evento_abrir(ahora() - t, n);
    if (senal_recibida) {
        arbol_cerrar(arbol);
        pdf_cerrar(doc);
        return codigo_senal();
    }

    Pool *pool = pool_nuevo(0);  // todos los núcleos (respeta ANACLETO_HILOS)
    Dispositivo *disp = NULL;
    Lienzo *lienzo_reuso = NULL;
    int reuso_w = 0, reuso_h = 0;
    int fallos = 0;
    for (int i = 4; i < argc; i++) {
        if (senal_recibida) break;
        int p = atoi(argv[i]);
        if (p < 1 || (n > 0 && p > n)) {
            evento_error("pagina", p, "la página no existe");
            fallos++;
            continue;
        }

        t = ahora();
        Rect caja = rect_vacio();  // caja visible en puntos (/UserUnit ya aplicado)
        int rotacion = 0;
        double userunit = 1;
        PdfPagina *pag = NULL;
        const PdfObj *pag_dict = NULL;
        if (arbol) {
            Hoja hoja;
            memset(&hoja, 0, sizeof hoja);
            AEstado pe = arbol_pagina(arbol, p - 1, &hoja);
            if (pe != A_OK) {
                evento_error("pagina", p, mensaje_estado(pe));
                fallos++;
                continue;
            }
            pag_dict = hoja.pagina;
            Rect u = hoja.crop;  // /CropBox ∩ /MediaBox, en unidades de usuario
            if (rect_vacio_p(u)) u = hoja.caja;
            rotacion = hoja.rotacion;
            userunit = hoja.userunit;
            if (!isfinite(userunit) || userunit <= 0) userunit = 1;
            // /UserUnit, una sola vez: el índice lo da aparte de la caja.
            caja = (Rect){u.x0 * userunit, u.y0 * userunit, u.x1 * userunit, u.y1 * userunit};
            // El dibujo necesita contenido y recursos, que solo da PdfPagina.
            pag = pdf_pagina(doc, p);
            if (!pag) {
                evento_error("pagina", p, "no se pudo abrir la página para dibujar");
                fallos++;
                continue;
            }
        } else {
            // pdf.h numera las páginas desde 1, igual que la arena, y
            // pdf_pagina_caja ya aplica /UserUnit: aquí no se multiplica otra vez.
            pag = pdf_pagina(doc, p);
            if (!pag) {
                evento_error("pagina", p, "no se pudo abrir la página");
                fallos++;
                continue;
            }
            caja = pdf_pagina_caja(pag);
            rotacion = pdf_pagina_rotacion(pag);
            userunit = pdf_pagina_userunit(pag);
        }
        // Localizar la página en un documento de 1 M de niveles puede tardar:
        // si llegó una señal mientras, no se empieza a dibujar.
        if (senal_recibida) {
            pdf_pagina_libre(pag);
            dispositivo_libre(disp);
            pool_libre(pool);
            arbol_cerrar(arbol);
            pdf_cerrar(doc);
            return codigo_senal();
        }

        double w = caja.x1 - caja.x0, h = caja.y1 - caja.y0;
        if (!isfinite(w) || !isfinite(h) || w <= 0 || h <= 0) {
            caja = (Rect){0, 0, 612, 792};
            w = 612;
            h = 792;
        }
        if (!isfinite(userunit) || userunit <= 0) userunit = 1;
        rotacion = ((rotacion % 360) + 360) % 360;
        if (rotacion == 90 || rotacion == 270) {
            double aux = w;
            w = h;
            h = aux;
        }
        int wpx, hpx;
        dimensiones_lienzo(w, h, lado, &wpx, &hpx);
        if ((long long)wpx * hpx > 268435456) {  // 256 Mpx: con más no hay dibujo digno
            evento_error("pagina", p, "la página pide demasiados píxeles para este lado");
            pdf_pagina_libre(pag);
            fallos++;
            continue;
        }

        // Lienzo transparente (ISO 32000-1 §11.4.7): el blanco del papel lo
        // pone lienzo_a_rgb al volcar, así que los modos de fusión sobre zonas
        // vacías no mezclan con un blanco pintado. Se reutiliza el lienzo de la
        // página anterior si coincide en tamaño y es pequeño.
        Lienzo *lienzo = NULL;
        if (lienzo_reuso && reuso_w == wpx && reuso_h == hpx) {
            lienzo = lienzo_reuso;
            lienzo_reuso = NULL;
            memset(lienzo_datos(lienzo), 0, (size_t)lienzo_paso(lienzo) * (size_t)hpx);
        } else {
            if (lienzo_reuso) {
                if (disp) dispositivo_reiniciar(disp, NULL);
                lienzo_libre(lienzo_reuso);
                lienzo_reuso = NULL;
            }
            lienzo = lienzo_nuevo(wpx, hpx);
        }
        if (!lienzo) {
            evento_error("pagina", p, mensaje_estado(A_ERR_MEMORIA));
            pdf_pagina_libre(pag);
            fallos++;
            continue;
        }
        if (!disp) {
            disp = pool ? dispositivo_nuevo(lienzo, pool) : NULL;
            if (disp) dispositivo_documento(disp, doc);
        } else {
            // Reutiliza el dispositivo de la página anterior con el lienzo.
            dispositivo_reiniciar(disp, lienzo);
        }
        if (!disp) {
            evento_error("pagina", p, mensaje_estado(A_ERR_MEMORIA));
            lienzo_libre(lienzo);
            pdf_pagina_libre(pag);
            fallos++;
            continue;
        }
        dispositivo_matriz(disp, matriz_pagina(caja, rotacion, (double)lado / (w > h ? w : h),
                                              userunit));
        AEstado dibujo = contenido_ejecutar(doc, pag, disp, disp);
        if (dibujo == A_OK && !senal_recibida) {
            if (!pag_dict) pag_dict = pdf_pagina_dict(pag);
            dibujar_anotaciones(doc, pag_dict, disp);
        }
        int conservar = (dibujo == A_OK && !senal_recibida &&
                         (size_t)wpx * (size_t)hpx <= 4194304u);
        // Vuelca los acumuladores sobre `lienzo`; si se conserva para la
        // siguiente página, mantiene vivos el pincel y los pintores de banda.
        dispositivo_reiniciar(disp, conservar ? lienzo : NULL);
        double tiempo = ahora() - t;
        pdf_pagina_libre(pag);
        if (senal_recibida) {
            dispositivo_libre(disp);
            lienzo_libre(lienzo);
            lienzo_libre(lienzo_reuso);
            pool_libre(pool);
            arbol_cerrar(arbol);
            pdf_cerrar(doc);
            return codigo_senal();
        }
        if (dibujo != A_OK) {
            evento_error("pagina", p, mensaje_estado(dibujo));
            lienzo_libre(lienzo);
            fallos++;
            continue;
        }
        evento_pagina(p, tiempo, w, h, wpx, hpx);
        // La tabla de fases se vuelca al terminar cada página (si
        // ANACLETO_TRAZA): así se ve lo medido aunque la siguiente se corte
        // por tiempo.
        perfil_fin();
        perfil_reinicia();

        // Volcado fuera de la medición: RGB compuesto sobre blanco y PPM
        // atómico (temporal + rename dentro de ppm_escribir).
        char ruta[4096];
        ruta_ppm(ruta, sizeof ruta, prefijo, p);
        const char *motivo = NULL;
        uint8_t *rgb = a_malloc((size_t)wpx * (size_t)hpx * 3);
        if (rgb) {
            lienzo_a_rgb(lienzo, rgb);
            if (ppm_escribir(ruta, rgb, wpx, hpx) != 0) motivo = "no se pudo escribir el PPM";
            free(rgb);
        } else {
            motivo = mensaje_estado(A_ERR_MEMORIA);
        }
        if (conservar && !senal_recibida) {
            lienzo_reuso = lienzo;
            reuso_w = wpx;
            reuso_h = hpx;
        } else {
            if (conservar) dispositivo_reiniciar(disp, NULL);
            lienzo_libre(lienzo);
        }
        if (senal_recibida) {
            dispositivo_libre(disp);
            lienzo_libre(lienzo_reuso);
            pool_libre(pool);
            arbol_cerrar(arbol);
            pdf_cerrar(doc);
            return codigo_senal();
        }
        if (motivo) {
            evento_error("pagina", p, motivo);
            fallos++;
        }
    }
    dispositivo_libre(disp);
    lienzo_libre(lienzo_reuso);
    pool_libre(pool);
    arbol_cerrar(arbol);
    pdf_cerrar(doc);
    if (senal_recibida) return codigo_senal();
    return fallos ? 1 : 0;
}
