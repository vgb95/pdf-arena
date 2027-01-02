// Pruebas de patron.c: celdas, recorte por /BBox, anidamiento, ciclos, límite de
// profundidad, corte subpíxel, color medio y caché.
#include <stdio.h>
#include <string.h>

#include "patron.h"

enum { MAX_MUESTRAS = 256 };

static int fallos;

#define COMPRUEBA(cond)                                          \
    do {                                                         \
        if (!(cond)) {                                           \
            fprintf(stderr, "FALLO %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            fallos++;                                            \
        }                                                        \
    } while (0)

static int cerca(double a, double b) {
    return fabs(a - b) < 1e-9;
}

static int color_cerca(Color a, Color b, double eps) {
    return fabs((double)a.r - (double)b.r) <= eps &&
           fabs((double)a.g - (double)b.g) <= eps &&
           fabs((double)a.b - (double)b.b) <= eps &&
           fabs((double)a.a - (double)b.a) <= eps;
}

// ------------------------------------------------------------------ registro de llamadas

typedef struct {
    int nceldas;
    int ncolores;
    const Patron *ultimo_patron;
    Matriz ultima_matriz;
    Rect ultima_region;
    Color ultimo_color;
    Matriz matrices[MAX_MUESTRAS];
    Rect regiones[MAX_MUESTRAS];
} Registro;

static void anota_celda(void *ctx, const Patron *hijo, Matriz m, Rect region) {
    Registro *r = ctx;
    if (r->nceldas < MAX_MUESTRAS) {
        r->matrices[r->nceldas] = m;
        r->regiones[r->nceldas] = region;
    }
    r->nceldas++;
    r->ultimo_patron = hijo;
    r->ultima_matriz = m;
    r->ultima_region = region;
}

static void anota_color(void *ctx, Color c, Rect region) {
    Registro *r = ctx;
    r->ncolores++;
    r->ultimo_color = c;
    r->ultima_region = region;
}

// ------------------------------------------------------------------ construcción y consulta

static void prueba_consulta(void) {
    static const uint8_t datos[4] = {'P', 'D', 'F', '!'};
    Patron *p = patron_nuevo();
    Patron *a = patron_nuevo();
    Patron *b = patron_nuevo();
    COMPRUEBA(p != NULL && a != NULL && b != NULL);

    patron_bbox(p, (Rect){1, 2, 3, 4});
    patron_paso(p, 5, 6);
    patron_matriz(p, (Matriz){2, 0, 0, 3, 4, 5});
    patron_contenido(p, datos, 3);
    patron_recursos(p, datos);
    patron_fondo(p, (Color){0.1f, 0.2f, 0.3f, 0.4f});

    COMPRUEBA(cerca(patron_bbox_de(p).x1, 3));
    COMPRUEBA(cerca(patron_xstep_de(p), 5));
    COMPRUEBA(cerca(patron_ystep_de(p), 6));
    COMPRUEBA(cerca(patron_matriz_de(p).f, 5));

    size_t n = 0;
    COMPRUEBA(patron_contenido_de(p, &n) == datos && n == 3);
    COMPRUEBA(patron_recursos_de(p) == (const void *)datos);
    COMPRUEBA(color_cerca(patron_fondo_de(p), (Color){0.1f, 0.2f, 0.3f, 0.4f}, 1e-6));

    COMPRUEBA(patron_num_hijos(p) == 0);
    COMPRUEBA(patron_hijo(p, "A", a, 0.5) == 0);
    COMPRUEBA(patron_hijo(p, "B", b, 0.25) == 0);
    COMPRUEBA(patron_num_hijos(p) == 2);
    COMPRUEBA(patron_buscar_hijo(p, "A") == a);
    COMPRUEBA(patron_buscar_hijo(p, "B") == b);
    COMPRUEBA(patron_buscar_hijo(p, "C") == NULL);

    const char *nombre = NULL;
    double peso = 0;
    COMPRUEBA(patron_hijo_en(p, 0, &nombre, &peso) == a);
    COMPRUEBA(nombre != NULL && strcmp(nombre, "A") == 0 && cerca(peso, 0.5));

    // Sustituir no duplica.
    COMPRUEBA(patron_hijo(p, "A", b, 0.75) == 0);
    COMPRUEBA(patron_num_hijos(p) == 2);
    COMPRUEBA(patron_buscar_hijo(p, "A") == b);

    patron_libre(p);
    patron_libre(a);
    patron_libre(b);
}

// ------------------------------------------------------------------ celdas

static void prueba_celdas_basicas(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 10, 10});
    patron_paso(p, 20, 20);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(32);
    COMPRUEBA(pp != NULL);
    patron_pintar(pp, p, matriz_identidad(), (Rect){0, 0, 100, 100}, anota_celda, &r);

    // [0,10]+20i toca [0,100] con área para i = 0..4 (i = 5 solo toca el borde).
    COMPRUEBA(r.nceldas == 25);
    COMPRUEBA(r.ultimo_patron == p);
    for (int k = 0; k < r.nceldas && k < MAX_MUESTRAS; k++) {
        int i = k % 5;
        int j = k / 5;
        COMPRUEBA(cerca(r.matrices[k].e, 20.0 * i));
        COMPRUEBA(cerca(r.matrices[k].f, 20.0 * j));
        COMPRUEBA(cerca(r.regiones[k].x0, 20.0 * i));
        COMPRUEBA(cerca(r.regiones[k].x1, 20.0 * i + 10));
        COMPRUEBA(cerca(r.regiones[k].y0, 20.0 * j));
        COMPRUEBA(cerca(r.regiones[k].y1, 20.0 * j + 10));
    }

    pintor_patron_libre(pp);
    patron_libre(p);
}

static void prueba_bbox_menor_que_paso(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 5, 5});
    patron_paso(p, 10, 10);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);
    patron_pintar(pp, p, matriz_identidad(), (Rect){0, 0, 15, 15}, anota_celda, &r);

    COMPRUEBA(r.nceldas == 4);
    COMPRUEBA(cerca(r.regiones[0].x1, 5));   // (0,0)
    COMPRUEBA(cerca(r.regiones[1].x0, 10));  // (1,0)
    COMPRUEBA(cerca(r.regiones[3].x0, 10));  // (1,1)
    COMPRUEBA(cerca(r.regiones[3].y0, 10));

    pintor_patron_libre(pp);
    patron_libre(p);
}

static void prueba_bbox_mayor_que_paso(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 30, 30});
    patron_paso(p, 20, 20);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);
    patron_pintar(pp, p, matriz_identidad(), (Rect){0, 0, 60, 60}, anota_celda, &r);

    // Celdas solapadas (ISO 32000-1 §8.7.3.1): se conserva la /BBox completa
    // (hasta 8x el paso), así que en [0,60]×[0,60] con paso 20 y BBox 30 se
    // emiten 4×4 = 16 celdas recortadas a la región, cada una de lado <= 30.
    COMPRUEBA(r.nceldas == 16);
    for (int k = 0; k < r.nceldas && k < MAX_MUESTRAS; k++) {
        double w = r.regiones[k].x1 - r.regiones[k].x0;
        double h = r.regiones[k].y1 - r.regiones[k].y0;
        COMPRUEBA(w > 0 && w <= 30.001);
        COMPRUEBA(h > 0 && h <= 30.001);
    }

    pintor_patron_libre(pp);
    patron_libre(p);
}

static void prueba_bbox_desplazada(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){5, 5, 15, 15});
    patron_paso(p, 20, 20);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);
    patron_pintar(pp, p, matriz_identidad(), (Rect){0, 0, 100, 100}, anota_celda, &r);

    // [5,15]+20i con i = 0..4.
    COMPRUEBA(r.nceldas == 25);
    COMPRUEBA(cerca(r.regiones[0].x0, 5));
    COMPRUEBA(cerca(r.regiones[0].x1, 15));
    COMPRUEBA(cerca(r.regiones[24].x0, 85));
    COMPRUEBA(cerca(r.regiones[24].y1, 95));

    pintor_patron_libre(pp);
    patron_libre(p);
}

static void prueba_paso_negativo(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 10, 10});
    patron_paso(p, -20, -20);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);
    patron_pintar(pp, p, matriz_identidad(), (Rect){0, 0, 100, 100}, anota_celda, &r);
    // El conjunto de celdas es el mismo que con paso positivo.
    COMPRUEBA(r.nceldas == 25);

    pintor_patron_libre(pp);
    patron_libre(p);
}

static void prueba_matriz_del_patron(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 10, 10});
    patron_paso(p, 20, 20);
    patron_matriz(p, (Matriz){2, 0, 0, 2, 0, 0});

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);
    patron_pintar(pp, p, matriz_identidad(), (Rect){0, 0, 100, 100}, anota_celda, &r);

    // Celda de 20 px de /BBox y 40 de periodo: i = 0..2.
    COMPRUEBA(r.nceldas == 9);
    COMPRUEBA(cerca(r.ultima_matriz.e, 80));
    COMPRUEBA(cerca(r.ultima_matriz.f, 80));
    COMPRUEBA(cerca(r.ultima_region.x1, 100));

    pintor_patron_libre(pp);
    patron_libre(p);
}

static void prueba_rotacion(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 10, 10});
    patron_paso(p, 10, 10);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);
    // Giro de 90° exacto.
    patron_pintar(pp, p, (Matriz){0, 1, -1, 0, 0, 0}, (Rect){0, 0, 100, 100}, anota_celda, &r);

    COMPRUEBA(r.nceldas == 100);
    for (int k = 0; k < r.nceldas && k < MAX_MUESTRAS; k++) {
        COMPRUEBA(r.regiones[k].x0 >= 0.0 && r.regiones[k].x1 <= 100.0);
        COMPRUEBA(r.regiones[k].y0 >= 0.0 && r.regiones[k].y1 <= 100.0);
        COMPRUEBA(r.regiones[k].x0 < r.regiones[k].x1);
        COMPRUEBA(r.regiones[k].y0 < r.regiones[k].y1);
    }

    pintor_patron_libre(pp);
    patron_libre(p);
}

// ------------------------------------------------------------------ color medio

static void prueba_subpixel(void) {
    Patron *p = patron_nuevo();
    Patron *hijo = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 10, 10});
    patron_paso(p, 10, 10);
    patron_fondo(p, (Color){1, 0, 0, 1});
    patron_fondo(hijo, (Color){0, 0, 1, 1});
    COMPRUEBA(patron_hijo(p, "A", hijo, 0.5) == 0);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);
    pintor_patron_color(pp, anota_color, &r);
    // Celda de 0,5 px: no se recorre, se resume.
    patron_pintar(pp, p, (Matriz){0.05, 0, 0, 0.05, 0, 0}, (Rect){0, 0, 50, 50},
                  anota_celda, &r);

    COMPRUEBA(r.nceldas == 0);
    COMPRUEBA(r.ncolores == 1);
    // 0,5·rojo + 0,5·azul.
    COMPRUEBA(color_cerca(r.ultimo_color, (Color){0.5f, 0, 0.5f, 1}, 1e-6));
    COMPRUEBA(cerca(r.ultima_region.x0, 0) && cerca(r.ultima_region.x1, 50));

    pintor_patron_libre(pp);
    patron_libre(p);
    patron_libre(hijo);
}

static void prueba_media_ponderada(void) {
    Patron *p = patron_nuevo();
    Patron *azul = patron_nuevo();
    Patron *verde = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 10, 10});
    patron_fondo(p, (Color){1, 0, 0, 1});
    patron_fondo(azul, (Color){0, 0, 1, 1});
    patron_fondo(verde, (Color){0, 1, 0, 1});
    COMPRUEBA(patron_hijo(p, "A", azul, 0.25) == 0);
    COMPRUEBA(patron_hijo(p, "B", verde, 0.5) == 0);

    PintorPatron *pp = pintor_patron_nuevo(8);
    Color c = patron_color_medio(pp, p, matriz_identidad());
    // 0,25·azul + 0,5·verde + 0,25·rojo.
    COMPRUEBA(color_cerca(c, (Color){0.25f, 0.5f, 0.25f, 1}, 1e-6));

    pintor_patron_libre(pp);
    patron_libre(p);
    patron_libre(azul);
    patron_libre(verde);
}

static void prueba_cache_media(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 10, 10});
    patron_paso(p, 10, 10);
    patron_fondo(p, (Color){1, 0, 0, 1});

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);
    pintor_patron_color(pp, anota_color, &r);

    Matriz m = {0.01, 0, 0, 0.01, 0, 0};  // celda de 0,1 px
    patron_pintar(pp, p, m, (Rect){0, 0, 50, 50}, anota_celda, &r);

    // Tres celdas más allá en dispositivo: en espacio del patrón es la misma
    // posición dentro del periodo, así que la clave coincide.
    Matriz m2 = m;
    m2.e = 3.0 * 10.0 * 0.01;
    patron_pintar(pp, p, m2, (Rect){0, 0, 50, 50}, anota_celda, &r);

    size_t aciertos = 0, fallos_cache = 0;
    pintor_patron_estadisticas(pp, &aciertos, &fallos_cache);
    COMPRUEBA(r.ncolores == 2);
    COMPRUEBA(fallos_cache == (size_t)1);
    COMPRUEBA(aciertos == (size_t)1);

    pintor_patron_libre(pp);
    patron_libre(p);
}

// ------------------------------------------------------------------ anidamiento, ciclos y límite

typedef struct {
    PintorPatron *pp;
    const Patron *raiz;
    const Patron *hijo;
    Registro *registro;
} ContextoAnidado;

static void pinta_anidado(void *ctx, const Patron *hijo, Matriz m, Rect region) {
    ContextoAnidado *c = ctx;
    if (hijo == c->raiz) patron_pintar(c->pp, c->hijo, m, region, pinta_anidado, ctx);
    else anota_celda(c->registro, hijo, m, region);
}

static void prueba_anidamiento(void) {
    Patron *padre = patron_nuevo();
    Patron *hijo = patron_nuevo();
    patron_bbox(padre, (Rect){0, 0, 100, 100});
    patron_paso(padre, 100, 100);
    patron_bbox(hijo, (Rect){0, 0, 50, 50});
    patron_paso(hijo, 50, 50);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(16);
    ContextoAnidado c = {pp, padre, hijo, &r};
    patron_pintar(pp, padre, matriz_identidad(), (Rect){0, 0, 100, 100}, pinta_anidado, &c);

    // Una celda del padre (100×100) y 2×2 celdas del hijo dentro.
    COMPRUEBA(r.nceldas == 4);
    COMPRUEBA(r.ultimo_patron == hijo);

    pintor_patron_libre(pp);
    patron_libre(padre);
    patron_libre(hijo);
}

typedef struct {
    PintorPatron *pp;
    Registro *registro;
} ContextoReentrada;

static void pinta_siguiente(void *ctx, const Patron *hijo, Matriz m, Rect region) {
    ContextoReentrada *c = ctx;
    anota_celda(c->registro, hijo, m, region);
    const Patron *siguiente = patron_buscar_hijo(hijo, "A");
    if (siguiente) patron_pintar(c->pp, siguiente, m, region, pinta_siguiente, ctx);
}

static void prueba_limite_profundidad(void) {
    Patron *cadena[6];
    // Primero se crean todos y después se enlazan: enlazar en el mismo bucle
    // guardaba cadena[k+1] antes de inicializarlo (puntero indeterminado) y el
    // recorrido lo desreferenciaba, que es el SEGFAULT del CI.
    for (int k = 0; k < 6; k++) {
        cadena[k] = patron_nuevo();
        patron_bbox(cadena[k], (Rect){0, 0, 10, 10});
        patron_paso(cadena[k], 10, 10);
    }
    for (int k = 0; k + 1 < 6; k++)
        COMPRUEBA(patron_hijo(cadena[k], "A", cadena[k + 1], 1.0) == 0);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(3);
    ContextoReentrada c = {pp, &r};
    patron_pintar(pp, cadena[0], matriz_identidad(), (Rect){0, 0, 10, 10}, pinta_siguiente, &c);
    COMPRUEBA(r.nceldas == 3);

    pintor_patron_libre(pp);
    for (int k = 0; k < 6; k++) patron_libre(cadena[k]);
}

static void prueba_ciclo(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 10, 10});
    patron_paso(p, 10, 10);
    COMPRUEBA(patron_hijo(p, "A", p, 1.0) == 0);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(64);
    ContextoReentrada c = {pp, &r};
    // La reentrada con la misma matriz se detecta como ciclo.
    patron_pintar(pp, p, matriz_identidad(), (Rect){0, 0, 10, 10}, pinta_siguiente, &c);
    COMPRUEBA(r.nceldas == 1);

    // El color medio también corta el ciclo.
    Color col = patron_color_medio(pp, p, matriz_identidad());
    COMPRUEBA(color_cerca(col, patron_fondo_de(p), 1e-6));

    pintor_patron_libre(pp);
    patron_libre(p);
}

// H2: anidar con una matriz distinta en cada nivel (escala ×0,99) esquiva el
// corte de ciclos, que compara patrón y matriz. Sin un presupuesto compartido,
// cada nivel expandía hasta 2^26 celdas y el contenido se ejecutaba sin fin.
typedef struct {
    PintorPatron *pp;
    int llamadas;
    int colores;
} ContextoEscalado;

static void pinta_escalado(void *ctx, const Patron *p, Matriz m, Rect region) {
    ContextoEscalado *c = ctx;
    c->llamadas++;
    const Patron *siguiente = patron_buscar_hijo(p, "A");
    if (!siguiente) return;
    Matriz mh = matriz_mul(m, (Matriz){0.99, 0, 0, 0.99, 0, 0});
    patron_pintar(c->pp, siguiente, mh, region, pinta_escalado, ctx);
}

static void cuenta_color_escalado(void *ctx, Color color, Rect region) {
    (void)color;
    (void)region;
    ((ContextoEscalado *)ctx)->colores++;
}

static void prueba_presupuesto_anidado(void) {
    // Grueso: celdas de 10×10 en la región de 100×100. Fino: celdas de 1×1
    // dentro de cada celda del grueso, para gastar el presupuesto anidando.
    Patron *grueso = patron_nuevo();
    Patron *fino = patron_nuevo();
    COMPRUEBA(grueso != NULL && fino != NULL);
    patron_bbox(grueso, (Rect){0, 0, 10, 10});
    patron_paso(grueso, 10, 10);
    patron_bbox(fino, (Rect){0, 0, 10, 10});
    patron_paso(fino, 1, 1);
    COMPRUEBA(patron_hijo(grueso, "A", fino, 1.0) == 0);
    COMPRUEBA(patron_hijo(fino, "A", fino, 1.0) == 0);

    PintorPatron *pp = pintor_patron_nuevo(64);
    COMPRUEBA(pp != NULL);
    pintor_patron_presupuesto(pp, 1000);

    ContextoEscalado c = {pp, 0, 0};
    pintor_patron_color(pp, cuenta_color_escalado, &c);
    patron_pintar(pp, grueso, matriz_identidad(), (Rect){0, 0, 100, 100}, pinta_escalado, &c);

    // Nunca se pinta más de lo presupuestado y lo que no cabe se resume con el
    // color medio en vez de seguir expandiéndose.
    COMPRUEBA(c.llamadas > 0);
    COMPRUEBA(c.llamadas <= 1000);
    COMPRUEBA(c.colores > 0);

    // Un pintado nuevo vuelve a tener el presupuesto entero.
    int primera = c.llamadas;
    patron_pintar(pp, grueso, matriz_identidad(), (Rect){0, 0, 100, 100}, pinta_escalado, &c);
    COMPRUEBA(c.llamadas > primera);
    COMPRUEBA(c.llamadas <= 2000);

    pintor_patron_libre(pp);
    patron_libre(grueso);
    patron_libre(fino);
}

// ------------------------------------------------------------------ mosaico profundo tipo babel

typedef struct {
    PintorPatron *pp;
    int llamadas;
} ContextoBabel;

static void pinta_babel(void *ctx, const Patron *hijo, Matriz m, Rect region) {
    ContextoBabel *c = ctx;
    c->llamadas++;
    const Patron *a = patron_buscar_hijo(hijo, "A");
    const Patron *b = patron_buscar_hijo(hijo, "B");
    if (!a) return;
    Matriz mh = matriz_mul(m, (Matriz){0.3, 0, 0, 0.3, 0, 0});
    patron_pintar(c->pp, a, mh, region, pinta_babel, ctx);
    patron_pintar(c->pp, b, mh, region, pinta_babel, ctx);
}

typedef struct {
    int n;
    int malos;
    Color esperado;
} CuentaColor;

static void cuenta_color(void *ctx, Color c, Rect region) {
    (void)region;
    CuentaColor *cc = ctx;
    cc->n++;
    if (!color_cerca(c, cc->esperado, 1e-5)) cc->malos++;
}

static void prueba_babel(void) {
    enum { NIVELES = 6 };
    Patron *nivel[NIVELES];
    // Primero se crean todos y después se enlazan: enlazar en el mismo bucle
    // guardaba nivel[k+1] antes de inicializarlo (puntero indeterminado) y
    // pinta_babel lo desreferencia, que es el SEGFAULT del CI.
    for (int k = 0; k < NIVELES; k++) {
        nivel[k] = patron_nuevo();
        patron_bbox(nivel[k], (Rect){0, 0, 10, 10});
        patron_paso(nivel[k], 10, 10);
        patron_fondo(nivel[k], (Color){1, 0, 0, 1});
    }
    for (int k = 0; k + 1 < NIVELES; k++) {
        COMPRUEBA(patron_hijo(nivel[k], "A", nivel[k + 1], 0.5) == 0);
        COMPRUEBA(patron_hijo(nivel[k], "B", nivel[k + 1], 0.5) == 0);
    }
    patron_fondo(nivel[NIVELES - 1], (Color){0.25f, 0.5f, 0.75f, 1});

    PintorPatron *pp = pintor_patron_nuevo(64);
    ContextoBabel cb = {pp, 0};
    CuentaColor cc = {0, 0, {0.25f, 0.5f, 0.75f, 1}};
    pintor_patron_color(pp, cuenta_color, &cc);
    patron_pintar(pp, nivel[0], matriz_identidad(), (Rect){0, 0, 50, 50}, pinta_babel, &cb);

    // Nivel 1: 5×5 celdas; nivel 2: 4×4 por cada hijo (2 hijos); el siguiente
    // nivel ya se queda por debajo del umbral y se resume con el color medio.
    COMPRUEBA(cb.llamadas > 100);
    COMPRUEBA(cb.llamadas < 2000000);
    COMPRUEBA(cc.n > 1000);
    COMPRUEBA(cc.malos == 0);

    size_t aciertos = 0, fallos_cache = 0;
    pintor_patron_estadisticas(pp, &aciertos, &fallos_cache);
    COMPRUEBA(fallos_cache <= (size_t)8);
    COMPRUEBA(aciertos > (size_t)1000);

    pintor_patron_libre(pp);
    for (int k = 0; k < NIVELES; k++) patron_libre(nivel[k]);
}

// El recorrido del color medio apilaba de golpe todos los hijos de cada marco:
// con dos hijos por nivel necesitaba 2·niveles+1 marcos. Con 40 niveles son 81,
// más que el límite de 64, así que a partir del nivel 31 devolvía el fondo del
// patrón (rojo) en vez del color del último nivel. Un marco por nivel lo evita.
static void prueba_media_profunda(void) {
    enum { NIVELES = 40 };
    Patron *nivel[NIVELES];
    // Como en las demás cadenas, se crean todos antes de enlazarlos: enlazar en
    // el mismo bucle usaría nivel[k+1] sin inicializar.
    for (int k = 0; k < NIVELES; k++) {
        nivel[k] = patron_nuevo();
        patron_bbox(nivel[k], (Rect){0, 0, 10, 10});
        patron_paso(nivel[k], 10, 10);
        patron_fondo(nivel[k], (Color){1, 0, 0, 1});
    }
    for (int k = 0; k + 1 < NIVELES; k++) {
        COMPRUEBA(patron_hijo(nivel[k], "A", nivel[k + 1], 0.5) == 0);
        COMPRUEBA(patron_hijo(nivel[k], "B", nivel[k + 1], 0.5) == 0);
    }
    patron_fondo(nivel[NIVELES - 1], (Color){0.25f, 0.5f, 0.75f, 1});

    PintorPatron *pp = pintor_patron_nuevo(64);
    Color c = patron_color_medio(pp, nivel[0], matriz_identidad());
    COMPRUEBA(color_cerca(c, (Color){0.25f, 0.5f, 0.75f, 1}, 1e-5));

    pintor_patron_libre(pp);
    for (int k = 0; k < NIVELES; k++) patron_libre(nivel[k]);
}

// ------------------------------------------------------------------ casos degenerados

static void prueba_degenerados(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 10, 10});
    patron_paso(p, 10, 10);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);

    // Región vacía.
    patron_pintar(pp, p, matriz_identidad(), (Rect){5, 5, 5, 10}, anota_celda, &r);
    // Matriz singular.
    patron_pintar(pp, p, (Matriz){0, 0, 0, 0, 0, 0}, (Rect){0, 0, 10, 10}, anota_celda, &r);
    // /BBox vacía.
    Patron *q = patron_nuevo();
    patron_bbox(q, (Rect){3, 3, 3, 3});
    patron_pintar(pp, q, matriz_identidad(), (Rect){0, 0, 10, 10}, anota_celda, &r);
    // Subpíxel sin callback de color: no se recorre nada.
    patron_pintar(pp, p, (Matriz){0.01, 0, 0, 0.01, 0, 0}, (Rect){0, 0, 10, 10},
                  anota_celda, &r);

    COMPRUEBA(r.nceldas == 0);
    COMPRUEBA(r.ncolores == 0);

    pintor_patron_libre(pp);
    patron_libre(p);
    patron_libre(q);
}

static void prueba_bbox_lejana(void) {
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0, 0, 120, 120});
    patron_paso(p, 10, 10);
    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);
    patron_pintar(pp, p, matriz_identidad(), (Rect){0, 0, 10, 10}, anota_celda, &r);
    // BBox = 12x paso (dentro del límite de 64x): debe emitir celdas que cubren [0,10]^2.
    COMPRUEBA(r.nceldas > 10);
    pintor_patron_libre(pp);
    patron_libre(p);
}

typedef struct {
    int nceldas;
    int vio_negativo;
    int cubrio_marca;
} MarcaLejos;

static void anota_marca_lejos(void *ctx, const Patron *hijo, Matriz m, Rect region) {
    (void)hijo;
    (void)region;
    MarcaLejos *ml = ctx;
    ml->nceldas++;
    if (m.e < -90.0) ml->vio_negativo = 1;
    // La marca [97.85, 99.35] x [0, 2.5] desplazada por m debe poder caer cerca de x=10.
    double mx0 = m.e + 97.85, mx1 = m.e + 99.35;
    if (mx0 <= 11.0 && mx1 >= 9.0 && m.f >= 0.0 && m.f <= 5.0) ml->cubrio_marca = 1;
}

static void prueba_mosaico_marca_lejos(void) {
    // BBox [0 0 187.65 2.95], XStep=0.95, YStep=1.95 (~197.5x paso) en [0,200]^2.
    Patron *p = patron_nuevo();
    patron_bbox(p, (Rect){0.0, 0.0, 187.65, 2.95});
    patron_paso(p, 0.95, 1.95);
    MarcaLejos ml = {0};
    PintorPatron *pp = pintor_patron_nuevo(8);
    patron_pintar(pp, p, matriz_identidad(), (Rect){0.0, 0.0, 200.0, 200.0},
                  anota_marca_lejos, &ml);
    COMPRUEBA(ml.nceldas == 42432);
    COMPRUEBA(ml.vio_negativo == 1);
    COMPRUEBA(ml.cubrio_marca == 1);
    pintor_patron_libre(pp);
    patron_libre(p);
}

static void prueba_profundidad_200(void) {
    enum { NIVELES = 200 };
    Patron *cadena[NIVELES];
    for (int k = 0; k < NIVELES; k++) {
        cadena[k] = patron_nuevo();
        COMPRUEBA(cadena[k] != NULL);
        patron_bbox(cadena[k], (Rect){0, 0, 10, 10});
        patron_paso(cadena[k], 10, 10);
    }
    for (int k = 0; k + 1 < NIVELES; k++)
        COMPRUEBA(patron_hijo(cadena[k], "A", cadena[k + 1], 1.0) == 0);

    Registro r = {0};
    PintorPatron *pp = pintor_patron_nuevo(256);
    COMPRUEBA(pp != NULL);
    ContextoReentrada c = {pp, &r};
    patron_pintar(pp, cadena[0], matriz_identidad(), (Rect){0, 0, 10, 10},
                  pinta_siguiente, &c);
    COMPRUEBA(r.nceldas == NIVELES);

    pintor_patron_libre(pp);
    for (int k = 0; k < NIVELES; k++) patron_libre(cadena[k]);
}

// ------------------------------------------------------------------ main

int main(void) {
    prueba_consulta();
    prueba_celdas_basicas();
    prueba_bbox_menor_que_paso();
    prueba_bbox_mayor_que_paso();
    prueba_bbox_lejana();
    prueba_mosaico_marca_lejos();
    prueba_bbox_desplazada();
    prueba_paso_negativo();
    prueba_matriz_del_patron();
    prueba_rotacion();
    prueba_subpixel();
    prueba_media_ponderada();
    prueba_cache_media();
    prueba_anidamiento();
    prueba_limite_profundidad();
    prueba_profundidad_200();
    prueba_ciclo();
    prueba_presupuesto_anidado();
    prueba_babel();
    prueba_media_profunda();
    prueba_degenerados();

    if (fallos) {
        fprintf(stderr, "%d comprobaciones fallidas\n", fallos);
        return 1;
    }
    printf("todas las pruebas pasan\n");
    return 0;
}
