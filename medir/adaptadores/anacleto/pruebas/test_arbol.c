// Pruebas del árbol de páginas, sin frameworks: main devuelve 0 si todo pasa.
//
// pdf.h declara funciones y tipos opacos, así que esta prueba trae su propio
// doble del documento: un árbol de objetos falso en memoria y las funciones
// pdf_* que arbol.c necesita. Si el enlace con todos los objetos de src/ choca
// con las de pdf.c, ejecutar.sh reintenta solo con arbol.o y este doble basta.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anacleto.h"
#include "arbol.h"
#include "pdf.h"

// ------------------------------------------------------------------ objetos falsos

// Nunca se define struct PdfObj: los objetos falsos se convierten a PdfObj* y
// las funciones pdf_* los recuperan. Así la prueba compila sea pdf.h opaco o no.
enum { FNULO, FNUM, FNOMBRE, FARRAY, FDICT };

typedef struct FNodo {
    int tipo;
    double num;
    const char *nombre;
    struct FNodo **items;  // array: elementos; diccionario: valores
    const char **claves;   // diccionario: claves, en paralelo a items
    int n;
} FNodo;

typedef struct {
    const char *clave;
    FNodo *valor;
} FPar;

static void **basura;
static size_t n_basura, cap_basura;

// Todo lo que se reserva queda apuntado para liberarlo al final.
static void *pedir(size_t tam) {
    void *p = calloc(1, tam ? tam : 1);
    if (!p) { fprintf(stderr, "prueba: sin memoria\n"); exit(2); }
    if (n_basura == cap_basura) {
        size_t capacidad = cap_basura ? cap_basura * 2 : 256;
        void **nuevos = realloc(basura, capacidad * sizeof *nuevos);
        if (!nuevos) { fprintf(stderr, "prueba: sin memoria\n"); exit(2); }
        basura = nuevos;
        cap_basura = capacidad;
    }
    basura[n_basura++] = p;
    return p;
}

static void limpiar(void) {
    for (size_t i = 0; i < n_basura; i++) free(basura[i]);
    free(basura);
    basura = NULL;
    n_basura = cap_basura = 0;
}

static FNodo *f_num(double v) {
    FNodo *x = pedir(sizeof *x);
    x->tipo = FNUM;
    x->num = v;
    return x;
}

static FNodo *f_nombre(const char *s) {
    FNodo *x = pedir(sizeof *x);
    x->tipo = FNOMBRE;
    x->nombre = s;
    return x;
}

static FNodo *f_array(FNodo **items, int n) {
    FNodo *x = pedir(sizeof *x);
    x->tipo = FARRAY;
    x->items = pedir((size_t)n * sizeof *x->items);
    if (n > 0) memcpy(x->items, items, (size_t)n * sizeof *x->items);
    x->n = n;
    return x;
}

static FNodo *f_dict(const FPar *pares, int n) {
    FNodo *x = pedir(sizeof *x);
    x->tipo = FDICT;
    x->claves = pedir((size_t)n * sizeof *x->claves);
    x->items = pedir((size_t)n * sizeof *x->items);
    for (int i = 0; i < n; i++) {
        x->claves[i] = pares[i].clave;
        x->items[i] = pares[i].valor;
    }
    x->n = n;
    return x;
}

#define FPAR(clave, valor) ((FPar){(clave), (valor)})
#define FDICT(...) f_dict((FPar[]){__VA_ARGS__}, (int)(sizeof((FPar[]){__VA_ARGS__}) / sizeof(FPar)))

// MediaBox/CropBox de cuatro números.
static FNodo *caja_falsa(double x0, double y0, double x1, double y1) {
    FNodo *v[4] = {f_num(x0), f_num(y0), f_num(x1), f_num(y1)};
    return f_array(v, 4);
}

static FNodo *pagina_falsa(void) {
    return FDICT(FPAR("Type", f_nombre("Page")));
}

// ------------------------------------------------------------------ doble de pdf.h

static FNodo *f_nodo(const PdfObj *o) {
    return (FNodo *)(uintptr_t)o;
}

const PdfObj *pdf_resolver(const PdfDoc *d, const PdfObj *o) {
    (void)d;  // sin referencias indirectas en el doble
    return o;
}

const PdfObj *pdf_dict_get(const PdfObj *o, const char *clave) {
    if (!o) return NULL;
    FNodo *n = f_nodo(o);
    if (n->tipo != FDICT) return NULL;
    for (int i = 0; i < n->n; i++) {
        if (strcmp(n->claves[i], clave) == 0) return (const PdfObj *)n->items[i];
    }
    return NULL;
}

const PdfObj *pdf_array_get(const PdfObj *o, int i) {
    if (!o) return NULL;
    FNodo *n = f_nodo(o);
    if (n->tipo != FARRAY || i < 0 || i >= n->n) return NULL;
    return (const PdfObj *)n->items[i];
}

int pdf_array_len(const PdfObj *o) {
    if (!o) return 0;
    FNodo *n = f_nodo(o);
    return n->tipo == FARRAY ? n->n : 0;
}

double pdf_num(const PdfObj *o, double por_defecto) {
    if (!o) return por_defecto;
    FNodo *n = f_nodo(o);
    return n->tipo == FNUM ? n->num : por_defecto;
}

// El documento falso no guarda nada: las funciones de arriba no lo miran.
static char documento_falso;

static PdfDoc *doc(void) {
    return (PdfDoc *)&documento_falso;
}

// ------------------------------------------------------------------ comprobaciones

static int fallos;

static void comprobar(int condicion, const char *que) {
    if (!condicion) {
        fprintf(stderr, "FALLO: %s\n", que);
        fallos++;
    }
}

// ------------------------------------------------------------------ pruebas

static void prueba_basica(void) {
    FNodo *recursos = FDICT(FPAR("Nombre", f_nombre("recursos de la raíz")));
    FNodo *recursos2 = FDICT(FPAR("Nombre", f_nombre("recursos del subárbol")));
    FNodo *a = pagina_falsa();
    FNodo *b = FDICT(FPAR("Type", f_nombre("Page")), FPAR("MediaBox", caja_falsa(10, 10, 50, 50)),
                     FPAR("UserUnit", f_num(2)));
    FNodo *c = FDICT(FPAR("Type", f_nombre("Page")), FPAR("CropBox", caja_falsa(0, 0, 25, 25)));
    FNodo *d = pagina_falsa();
    FNodo *p = FDICT(FPAR("Type", f_nombre("Pages")),
                     FPAR("Kids", f_array((FNodo *[]){b, c}, 2)),
                     FPAR("Rotate", f_num(180)), FPAR("Resources", recursos2));
    FNodo *raiz = FDICT(FPAR("Type", f_nombre("Pages")),
                        FPAR("Kids", f_array((FNodo *[]){a, p, d}, 3)),
                        FPAR("MediaBox", caja_falsa(0, 0, 200, 100)), FPAR("Resources", recursos),
                        FPAR("Rotate", f_num(90)), FPAR("Count", f_num(999)));

    Arbol *arb = NULL;
    comprobar(arbol_abrir(doc(), (const PdfObj *)raiz, &arb) == A_OK, "abre el árbol básico");
    if (!arb) return;
    comprobar(arbol_paginas(arb) == 4, "cuenta 4 páginas aunque /Count diga 999");

    Hoja h;
    comprobar(arbol_pagina(arb, 0, &h) == A_OK, "pide la página 0");
    comprobar(h.pagina == (const PdfObj *)a, "la página 0 es la primera hoja");
    comprobar(h.caja.x0 == 0 && h.caja.y0 == 0 && h.caja.x1 == 200 && h.caja.y1 == 100,
              "hereda la MediaBox de la raíz");
    comprobar(h.crop.x1 == 200 && h.crop.y1 == 100, "sin CropBox, crop es la caja");
    comprobar(h.rotacion == 90, "hereda la rotación de la raíz");
    comprobar(h.userunit == 1, "UserUnit por defecto 1");
    comprobar(h.recursos == (const PdfObj *)recursos, "hereda los recursos de la raíz");

    comprobar(arbol_pagina(arb, 1, &h) == A_OK, "pide la página 1");
    comprobar(h.pagina == (const PdfObj *)b, "la página 1 es la segunda hoja");
    comprobar(h.caja.x0 == 10 && h.caja.y1 == 50, "la MediaBox propia manda");
    comprobar(h.rotacion == 180, "la rotación del subárbol manda sobre la raíz");
    comprobar(h.userunit == 2, "hereda UserUnit del nodo");
    comprobar(h.recursos == (const PdfObj *)recursos2, "hereda los recursos del subárbol");

    comprobar(arbol_pagina(arb, 2, &h) == A_OK, "pide la página 2");
    comprobar(h.pagina == (const PdfObj *)c, "la página 2 es la tercera hoja");
    comprobar(h.caja.x1 == 200 && h.caja.y1 == 100, "la MediaBox no se pierde al bajar");
    comprobar(h.crop.x0 == 0 && h.crop.y0 == 0 && h.crop.x1 == 25 && h.crop.y1 == 25,
              "la CropBox propia se recorta a la caja");
    comprobar(h.rotacion == 180, "la rotación sigue siendo la del subárbol");
    comprobar(h.userunit == 1, "el UserUnit de la página anterior no se filtra");

    comprobar(arbol_pagina(arb, 3, &h) == A_OK, "pide la página 3");
    comprobar(h.pagina == (const PdfObj *)d, "la página 3 es la cuarta hoja");
    comprobar(h.rotacion == 90, "al salir del subárbol se restaura la rotación");
    comprobar(h.recursos == (const PdfObj *)recursos, "al salir del subárbol se restauran los recursos");

    comprobar(arbol_pagina(arb, -1, &h) == A_ERR_PAGINA, "la página -1 no existe");
    comprobar(arbol_pagina(arb, 4, &h) == A_ERR_PAGINA, "la página 4 no existe");
    arbol_cerrar(arb);
}

static void prueba_catalogo_y_vacio(void) {
    FNodo *hoja = pagina_falsa();
    FNodo *raiz = FDICT(FPAR("Type", f_nombre("Pages")),
                        FPAR("Kids", f_array((FNodo *[]){hoja}, 1)));
    FNodo *catalogo = FDICT(FPAR("Type", f_nombre("Catalog")), FPAR("Pages", raiz));

    Arbol *arb = NULL;
    comprobar(arbol_abrir(doc(), (const PdfObj *)catalogo, &arb) == A_OK, "abre desde el catálogo");
    comprobar(arb && arbol_paginas(arb) == 1, "el catálogo lleva a su /Pages");
    arbol_cerrar(arb);

    // Un /Pages con /Kids vacío: cero páginas.
    FNodo *vacio = FDICT(FPAR("Type", f_nombre("Pages")), FPAR("Kids", f_array(NULL, 0)));
    arb = NULL;
    comprobar(arbol_abrir(doc(), (const PdfObj *)vacio, &arb) == A_OK, "abre un árbol vacío");
    comprobar(arb && arbol_paginas(arb) == 0, "el árbol vacío tiene 0 páginas");
    Hoja h;
    comprobar(arbol_pagina(arb, 0, &h) == A_ERR_PAGINA, "en un árbol vacío no hay página 0");
    arbol_cerrar(arb);

    // La raíz es ya una página suelta.
    FNodo *suelta = pagina_falsa();
    arb = NULL;
    comprobar(arbol_abrir(doc(), (const PdfObj *)suelta, &arb) == A_OK, "abre una página suelta");
    comprobar(arb && arbol_paginas(arb) == 1, "la página suelta cuenta 1");
    if (arb && arbol_pagina(arb, 0, &h) == A_OK) {
        comprobar(h.caja.x1 == 612 && h.caja.y1 == 792, "sin MediaBox se usa carta");
    }
    arbol_cerrar(arb);

    comprobar(arbol_abrir(doc(), NULL, &arb) == A_ERR_FORMATO, "sin raíz no hay árbol");
}

static void prueba_ciclos(void) {
    // La raíz se contiene a sí misma.
    FNodo *raiz = FDICT(FPAR("Kids", NULL), FPAR("Count", f_num(999)));
    FNodo *hijos = f_array((FNodo *[]){pagina_falsa(), raiz}, 2);
    raiz->items[0] = hijos;

    Arbol *arb = NULL;
    comprobar(arbol_abrir(doc(), (const PdfObj *)raiz, &arb) == A_OK, "abre un árbol con un ciclo");
    comprobar(arb && arbol_paginas(arb) == 1, "el ciclo no cuelga ni duplica páginas");
    arbol_cerrar(arb);

    // Ciclo de dos nodos.
    FNodo *raiz2 = FDICT(FPAR("Kids", NULL));
    FNodo *p2 = FDICT(FPAR("Kids", NULL));
    raiz2->items[0] = f_array((FNodo *[]){p2}, 1);
    p2->items[0] = f_array((FNodo *[]){pagina_falsa(), raiz2}, 2);
    arb = NULL;
    comprobar(arbol_abrir(doc(), (const PdfObj *)raiz2, &arb) == A_OK, "abre un ciclo de dos nodos");
    comprobar(arb && arbol_paginas(arb) == 1, "el ciclo de dos nodos termina");
    arbol_cerrar(arb);

    // Subárbol compartido: se cuenta una vez.
    FNodo *repetida = pagina_falsa();
    FNodo *compartida = FDICT(FPAR("Kids", f_array((FNodo *[]){repetida, repetida}, 2)));
    arb = NULL;
    comprobar(arbol_abrir(doc(), (const PdfObj *)compartida, &arb) == A_OK, "abre un subárbol compartido");
    comprobar(arb && arbol_paginas(arb) == 1, "el nodo repetido se cuenta una vez");
    arbol_cerrar(arb);
}

static void prueba_rotaciones_y_cajas(void) {
    FNodo *r1 = FDICT(FPAR("Type", f_nombre("Page")), FPAR("Rotate", f_num(-90)));
    FNodo *r2 = FDICT(FPAR("Type", f_nombre("Page")), FPAR("Rotate", f_num(450)));
    FNodo *r3 = FDICT(FPAR("Type", f_nombre("Page")), FPAR("Rotate", f_num(0)));
    FNodo *invertida = FDICT(FPAR("MediaBox", caja_falsa(100, 100, 0, 0)));
    FNodo *corta = FDICT(FPAR("MediaBox", f_array((FNodo *[]){f_num(10), f_num(20)}, 2)));
    FNodo *fuera = FDICT(FPAR("MediaBox", caja_falsa(0, 0, 100, 100)),
                         FPAR("CropBox", caja_falsa(200, 200, 300, 300)));
    FNodo *raiz = FDICT(FPAR("Kids", f_array((FNodo *[]){r1, r2, r3, invertida, corta, fuera}, 6)));

    Arbol *arb = NULL;
    comprobar(arbol_abrir(doc(), (const PdfObj *)raiz, &arb) == A_OK, "abre el árbol de rotaciones");
    if (!arb) return;
    Hoja h;
    comprobar(arbol_pagina(arb, 0, &h) == A_OK && h.rotacion == 270, "-90 se normaliza a 270");
    comprobar(arbol_pagina(arb, 1, &h) == A_OK && h.rotacion == 90, "450 se normaliza a 90");
    comprobar(arbol_pagina(arb, 2, &h) == A_OK && h.rotacion == 0, "0 se queda en 0");
    comprobar(arbol_pagina(arb, 3, &h) == A_OK && h.caja.x0 == 0 && h.caja.y1 == 100,
              "una caja invertida se normaliza");
    comprobar(arbol_pagina(arb, 4, &h) == A_OK && h.caja.x1 == 612 && h.caja.y1 == 792,
              "una caja incompleta cae en carta");
    comprobar(arbol_pagina(arb, 5, &h) == A_OK && h.crop.x1 == 100 && h.crop.y1 == 100,
              "una CropBox fuera de la caja se ignora");
    arbol_cerrar(arb);
}

// Cadena degenerada como la del infinito: nodo k = /Kids [página k, nodo k+1].
static FNodo *cadena_profunda(int profundidad, FNodo **paginas) {
    FNodo *siguiente = NULL;
    for (int k = profundidad - 1; k >= 0; k--) {
        FNodo *pg = pagina_falsa();
        paginas[k] = pg;
        FNodo *hijos[2] = {pg, siguiente};
        FNodo *kids = f_array(hijos, siguiente ? 2 : 1);
        if (k == 0) {
            siguiente = FDICT(FPAR("Kids", kids), FPAR("MediaBox", caja_falsa(0, 0, 300, 200)));
        } else if (k == 1000) {
            siguiente = FDICT(FPAR("Kids", kids), FPAR("Rotate", f_num(90)));
        } else if (k == 2000) {
            siguiente = FDICT(FPAR("Kids", kids), FPAR("Rotate", f_num(180)));
        } else {
            siguiente = FDICT(FPAR("Kids", kids));
        }
    }
    return siguiente;
}

static void prueba_cadena(void) {
    // 250.000 es más hondo que la pila de un proceso normal y mantiene la prueba
    // rápida; el módulo está pensado para el millón del infinito.
    enum { PROFUNDIDAD = 250000 };
    FNodo **paginas = pedir(sizeof(FNodo *) * PROFUNDIDAD);
    FNodo *raiz = cadena_profunda(PROFUNDIDAD, paginas);

    Arbol *arb = NULL;
    comprobar(arbol_abrir(doc(), (const PdfObj *)raiz, &arb) == A_OK, "abre una cadena de 250.000 nodos");
    if (!arb) return;
    comprobar(arbol_paginas(arb) == PROFUNDIDAD, "cuenta las 250.000 páginas de la cadena");

    Hoja h;
    comprobar(arbol_pagina(arb, 0, &h) == A_OK && h.pagina == (const PdfObj *)paginas[0],
              "primera página de la cadena");
    comprobar(arbol_pagina(arb, PROFUNDIDAD - 1, &h) == A_OK &&
                  h.pagina == (const PdfObj *)paginas[PROFUNDIDAD - 1],
              "última página de la cadena");
    comprobar(arbol_pagina(arb, 500, &h) == A_OK && h.caja.x1 == 300 && h.caja.y1 == 200,
              "la MediaBox llega 250.000 niveles");
    comprobar(arbol_pagina(arb, 999, &h) == A_OK && h.rotacion == 0, "antes del cambio no hay rotación");
    comprobar(arbol_pagina(arb, 1000, &h) == A_OK && h.rotacion == 90, "el cambio de rotación entra");
    comprobar(arbol_pagina(arb, 1999, &h) == A_OK && h.rotacion == 90, "sigue el primer cambio");
    comprobar(arbol_pagina(arb, 2000, &h) == A_OK && h.rotacion == 180, "el segundo cambio manda");
    comprobar(arbol_pagina(arb, 2499, &h) == A_OK && h.rotacion == 180, "sigue el segundo cambio");
    comprobar(arbol_pagina(arb, PROFUNDIDAD - 1, &h) == A_OK && h.rotacion == 180,
              "la rotación no se pierde al final");
    arbol_cerrar(arb);
}

int main(void) {
    prueba_basica();
    prueba_catalogo_y_vacio();
    prueba_ciclos();
    prueba_rotaciones_y_cajas();
    prueba_cadena();
    limpiar();
    if (fallos) {
        fprintf(stderr, "%d fallo(s)\n", fallos);
        return 1;
    }
    printf("test_arbol: todo correcto\n");
    return 0;
}
