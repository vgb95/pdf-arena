// Árbol de páginas de un PDF: recorrido iterativo, herencia e índice por página.
//
// Ataca al monstruo `infinito`: su árbol es una cadena degenerada de 1.000.000 de
// nodos /Pages (/Kids = [página k, nodo k+1]), así que la profundidad desborda
// cualquier recursión y /Count no es de fiar. Se recorre una sola vez con pila
// propia (nunca la del proceso) y se guarda, por página, el puntero a su objeto
// /Page (8 bytes) y un índice a la tabla de atributos heredados (4 bytes); los
// atributos iguales consecutivos comparten entrada. Con 1 M de páginas el índice
// queda en ~12 MB; durante el recorrido se suman la pila (~24 MB) y la tabla de
// nodos visitados (~16 MB), y ambas se liberan al terminar.

#include "arbol.h"

#include <limits.h>

// ------------------------------------------------------------------ nodos visitados

// Conjunto de punteros con sondeo lineal. Sirve para no volver a entrar en un
// nodo: así se cortan los ciclos de /Kids y los subárboles compartidos.
typedef struct {
    const PdfObj **claves;
    size_t capacidad;  // potencia de dos, o 0
    size_t ocupados;
} Visitados;

static size_t mezcla(const void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33;
    x *= UINT64_C(0xc4ceb9fe1a85ec53);
    x ^= x >> 33;
    return (size_t)x;
}

static void visitados_liberar(Visitados *v) {
    free(v->claves);
    v->claves = NULL;
    v->capacidad = 0;
    v->ocupados = 0;
}

static int visitados_crecer(Visitados *v) {
    size_t capacidad = v->capacidad ? v->capacidad * 2 : 64;
    const PdfObj **nuevas = a_calloc(capacidad, sizeof *nuevas);
    if (!nuevas) return 0;
    size_t mascara = capacidad - 1;
    for (size_t i = 0; i < v->capacidad; i++) {
        const PdfObj *o = v->claves[i];
        if (!o) continue;
        size_t j = mezcla(o) & mascara;
        while (nuevas[j]) j = (j + 1) & mascara;
        nuevas[j] = o;
    }
    free(v->claves);
    v->claves = nuevas;
    v->capacidad = capacidad;
    return 1;
}

// 1: nuevo, 0: ya estaba, -1: sin memoria.
static int visitados_insertar(Visitados *v, const PdfObj *o) {
    if (!v->capacidad || (v->ocupados + 1) * 10 > v->capacidad * 7) {
        if (!visitados_crecer(v)) return -1;
    }
    size_t mascara = v->capacidad - 1;
    size_t i = mezcla(o) & mascara;
    while (v->claves[i]) {
        if (v->claves[i] == o) return 0;
        i = (i + 1) & mascara;
    }
    v->claves[i] = o;
    v->ocupados++;
    return 1;
}

// ------------------------------------------------------------------ herencia

// Atributos heredables vigentes en un punto del recorrido. Un campo a NULL (o el
// valor por defecto) significa que ningún ancestro lo ha fijado.
typedef struct {
    const PdfObj *media;
    const PdfObj *crop;
    const PdfObj *recursos;
    int rotacion;
    double userunit;
} Estado;

static Estado estado_inicial(void) {
    return (Estado){NULL, NULL, NULL, 0, 1.0};
}

static int estado_igual(const Estado *x, const Estado *y) {
    return x->media == y->media && x->crop == y->crop && x->recursos == y->recursos &&
           x->rotacion == y->rotacion && x->userunit == y->userunit;
}

// Un marco de la pila: los hijos que quedan por ver y cuántos cambios de estado
// hay que deshacer al salir.
typedef struct {
    const PdfObj *hijos;
    int n_hijos;
    int i;
    uint32_t estado_padre;  // longitud de la pila de cambios al entrar
} Marco;

struct Arbol {
    PdfDoc *doc;
    const PdfObj *raiz;
    const PdfObj **paginas;  // objeto /Page de cada página
    uint32_t *estados;       // índice en tabla_estados
    int n_paginas;
    int cap_paginas;
    Estado *tabla_estados;  // atributos distintos, compartidos entre páginas
    uint32_t n_estados;
    uint32_t cap_estados;
};

// ------------------------------------------------------------------ lectura de objetos

// pdf_resolver tolera NULL en muchas implementaciones, pero no está prometido:
// aquí se comprueba antes.
static const PdfObj *res(PdfDoc *d, const PdfObj *o) {
    return o ? pdf_resolver(d, o) : NULL;
}

static int normalizar_rotacion(double r) {
    if (!(r > -1e9 && r < 1e9)) return 0;  // fuera de rango: ni se intenta
    long cuartos = lround(r / 90.0);
    return (int)(((cuartos % 4) + 4) % 4) * 90;
}

// Aplica al estado los atributos que el nodo fije (los suyos mandan sobre los
// heredados). No borra nada: un nodo sin /Rotate conserva el de su padre.
static void aplicar(PdfDoc *d, const PdfObj *nodo, Estado *e) {
    const PdfObj *o = res(d, pdf_dict_get(d, nodo, "MediaBox"));
    if (o) e->media = o;
    o = res(d, pdf_dict_get(d, nodo, "CropBox"));
    if (o) e->crop = o;
    o = res(d, pdf_dict_get(d, nodo, "Resources"));
    if (o) e->recursos = o;
    o = res(d, pdf_dict_get(d, nodo, "Rotate"));
    if (o) {
        double r = pdf_num(o, NAN);
        if (!isnan(r)) e->rotacion = normalizar_rotacion(r);
    }
    o = res(d, pdf_dict_get(d, nodo, "UserUnit"));
    if (o) {
        double u = pdf_num(o, NAN);
        if (!isnan(u) && u > 0 && isfinite(u)) e->userunit = u;
    }
}

// ------------------------------------------------------------------ índice

static AEstado anadir_pagina(Arbol *a, const PdfObj *pagina, const Estado *e) {
    if (a->n_paginas == INT_MAX) return A_ERR_LIMITE;
    if (a->n_paginas == a->cap_paginas) {
        if (a->cap_paginas > INT_MAX - a->cap_paginas / 2 - 64) return A_ERR_LIMITE;
        int capacidad = a->cap_paginas ? a->cap_paginas + a->cap_paginas / 2 + 64 : 256;
        const PdfObj **nuevas = a_realloc(a->paginas, (size_t)capacidad * sizeof *nuevas);
        if (!nuevas) return A_ERR_MEMORIA;
        a->paginas = nuevas;
        uint32_t *ids = a_realloc(a->estados, (size_t)capacidad * sizeof *ids);
        if (!ids) return A_ERR_MEMORIA;
        a->estados = ids;
        a->cap_paginas = capacidad;
    }
    uint32_t id;
    if (a->n_estados > 0 && estado_igual(&a->tabla_estados[a->n_estados - 1], e)) {
        id = a->n_estados - 1;  // el mismo estado que la página anterior
    } else {
        if (a->n_estados == UINT32_MAX) return A_ERR_LIMITE;
        if (a->n_estados == a->cap_estados) {
            uint32_t capacidad = a->cap_estados ? a->cap_estados + a->cap_estados / 2 + 16 : 64;
            if (capacidad <= a->cap_estados) return A_ERR_LIMITE;
            Estado *nuevos = a_realloc(a->tabla_estados, (size_t)capacidad * sizeof *nuevos);
            if (!nuevos) return A_ERR_MEMORIA;
            a->tabla_estados = nuevos;
            a->cap_estados = capacidad;
        }
        a->tabla_estados[a->n_estados] = *e;
        id = a->n_estados++;
    }
    a->paginas[a->n_paginas] = pagina;
    a->estados[a->n_paginas] = id;
    a->n_paginas++;
    return A_OK;
}

// ------------------------------------------------------------------ recorrido

static int apilar_marco(Marco **pila, size_t *n, size_t *cap, const PdfObj *hijos,
                        int n_hijos, uint32_t estado_padre) {
    if (*n == *cap) {
        size_t capacidad = *cap ? *cap + *cap / 2 + 64 : 256;
        Marco *nueva = a_realloc(*pila, capacidad * sizeof *nueva);
        if (!nueva) return 0;
        *pila = nueva;
        *cap = capacidad;
    }
    (*pila)[*n] = (Marco){hijos, n_hijos, 0, estado_padre};
    (*n)++;
    return 1;
}

static int apilar_cambio(Estado **pila, size_t *n, size_t *cap, Estado anterior) {
    if (*n == *cap) {
        size_t capacidad = *cap ? *cap + *cap / 2 + 16 : 32;
        Estado *nueva = a_realloc(*pila, capacidad * sizeof *nueva);
        if (!nueva) return 0;
        *pila = nueva;
        *cap = capacidad;
    }
    (*pila)[(*n)++] = anterior;
    return 1;
}

static AEstado recorrer(Arbol *a) {
    PdfDoc *d = a->doc;
    AEstado r = A_OK;
    Visitados vistos = {0};
    Marco *pila = NULL;
    size_t n_pila = 0, cap_pila = 0;
    Estado *cambios = NULL;
    size_t n_cambios = 0, cap_cambios = 0;
    Estado actual = estado_inicial();
    const PdfObj *raiz = a->raiz;

    int visita = visitados_insertar(&vistos, raiz);
    if (visita < 0) { r = A_ERR_MEMORIA; goto fin; }
    if (visita == 0) { r = A_ERR_FORMATO; goto fin; }

    Estado antes = actual;
    aplicar(d, raiz, &actual);
    if (!estado_igual(&antes, &actual) && !apilar_cambio(&cambios, &n_cambios, &cap_cambios, antes)) {
        r = A_ERR_MEMORIA;
        goto fin;
    }
    const PdfObj *hijos = res(d, pdf_dict_get(d, raiz, "Kids"));
    // Un nodo con /Kids es interior; sin /Kids se toma por página (no hay otra señal).
    if (hijos) {
        if (!apilar_marco(&pila, &n_pila, &cap_pila, hijos, pdf_array_len(hijos), 0)) {
            r = A_ERR_MEMORIA;
            goto fin;
        }
    } else {
        r = anadir_pagina(a, raiz, &actual);  // la raíz es una página suelta
        if (r != A_OK) goto fin;
    }

    while (n_pila > 0) {
        Marco *m = &pila[n_pila - 1];
        if (m->i >= m->n_hijos) {
            while (n_cambios > m->estado_padre) actual = cambios[--n_cambios];
            n_pila--;
            continue;
        }
        const PdfObj *hijo = res(d, pdf_array_get(d, m->hijos, m->i));
        m->i++;
        if (!hijo) continue;  // hueco roto en /Kids: se salta
        visita = visitados_insertar(&vistos, hijo);
        if (visita < 0) { r = A_ERR_MEMORIA; goto fin; }
        if (visita == 0) continue;  // ciclo o nodo repetido

        Estado guardado = actual;
        aplicar(d, hijo, &actual);
        const PdfObj *h_kids = res(d, pdf_dict_get(d, hijo, "Kids"));
        if (h_kids) {
            if (n_cambios > UINT32_MAX) { r = A_ERR_LIMITE; goto fin; }
            uint32_t base = (uint32_t)n_cambios;
            if (!estado_igual(&guardado, &actual) &&
                !apilar_cambio(&cambios, &n_cambios, &cap_cambios, guardado)) {
                r = A_ERR_MEMORIA;
                goto fin;
            }
            // m puede quedar colgando si el realloc mueve la pila: no se usa después.
            if (!apilar_marco(&pila, &n_pila, &cap_pila, h_kids, pdf_array_len(h_kids), base)) {
                r = A_ERR_MEMORIA;
                goto fin;
            }
        } else {
            r = anadir_pagina(a, hijo, &actual);
            if (r != A_OK) goto fin;
            actual = guardado;  // los atributos de la página no pasan a la siguiente
        }
    }

fin:
    free(pila);
    free(cambios);
    visitados_liberar(&vistos);
    return r;
}

// ------------------------------------------------------------------ API

AEstado arbol_abrir(PdfDoc *d, const PdfObj *raiz, Arbol **a) {
    if (!a) return A_ERR_FORMATO;
    *a = NULL;
    if (!d || !raiz) return A_ERR_FORMATO;
    Arbol *arb = a_calloc(1, sizeof *arb);
    if (!arb) return A_ERR_MEMORIA;
    arb->doc = d;
    const PdfObj *r = res(d, raiz);
    if (!r) {
        free(arb);
        return A_ERR_FORMATO;
    }
    const PdfObj *pages = res(d, pdf_dict_get(d, r, "Pages"));
    if (pages) r = pages;  // nos han dado el catálogo
    arb->raiz = r;
    AEstado e = recorrer(arb);
    if (e != A_OK) {
        arbol_cerrar(arb);
        return e;
    }
    *a = arb;
    return A_OK;
}

int arbol_paginas(const Arbol *a) {
    return a ? a->n_paginas : 0;
}

// Lee los cuatro números de una caja. 0 si falta alguno o no es un número.
static int numeros_de_caja(PdfDoc *d, const PdfObj *o, double v[4]) {
    if (!o) return 0;
    const PdfObj *caja = res(d, o);
    if (!caja) return 0;
    for (int i = 0; i < 4; i++) {
        const PdfObj *x = res(d, pdf_array_get(d, caja, i));
        if (!x) return 0;
        v[i] = pdf_num(x, NAN);
        if (isnan(v[i]) || !isfinite(v[i])) return 0;
    }
    return 1;
}

static Rect caja_de(PdfDoc *d, const PdfObj *media) {
    double v[4];
    if (!numeros_de_caja(d, media, v)) return (Rect){0, 0, 612, 792};  // carta, por si falta
    return (Rect){fmin(v[0], v[2]), fmin(v[1], v[3]), fmax(v[0], v[2]), fmax(v[1], v[3])};
}

static Rect crop_de(PdfDoc *d, const PdfObj *crop, Rect caja) {
    double v[4];
    if (!numeros_de_caja(d, crop, v)) return caja;
    Rect c = {fmin(v[0], v[2]), fmin(v[1], v[3]), fmax(v[0], v[2]), fmax(v[1], v[3])};
    Rect dentro = rect_interseca(c, caja);
    return rect_vacio_p(dentro) ? caja : dentro;  // una CropBox fuera de la caja se ignora
}

AEstado arbol_pagina(Arbol *a, int n, Hoja *h) {
    if (!a || !h || n < 0 || n >= a->n_paginas) return A_ERR_PAGINA;
    const Estado *e = &a->tabla_estados[a->estados[n]];
    h->pagina = a->paginas[n];
    h->recursos = e->recursos;
    h->caja = caja_de(a->doc, e->media);
    h->crop = crop_de(a->doc, e->crop, h->caja);
    h->rotacion = e->rotacion;
    h->userunit = e->userunit;
    return A_OK;
}

void arbol_cerrar(Arbol *a) {
    if (!a) return;
    free(a->paginas);
    free(a->estados);
    free(a->tabla_estados);
    free(a);
}
