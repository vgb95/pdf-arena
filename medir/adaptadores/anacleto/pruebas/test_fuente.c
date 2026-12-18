// Pruebas del módulo de fuentes.
//
// Sin frameworks: un main que devuelve 0 si todo pasa. Las pruebas de fuentes
// incrustadas se omiten si el sistema no tiene ninguna.

#include "fuente.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fallos;

static void comprueba(int condicion, const char *que) {
    if (!condicion) {
        fprintf(stderr, "FALLO: %s\n", que);
        fallos++;
    }
}

static void casi_igual(double a, double b, double tolerancia, const char *que) {
    if (!(fabs(a - b) <= tolerancia)) {
        fprintf(stderr, "FALLO: %s (%g != %g)\n", que, a, b);
        fallos++;
    }
}

static int misma_ruta(const RutaGlifo *a, const RutaGlifo *b) {
    if (a->n != b->n) return 0;
    for (size_t k = 0; k < a->n; k++) {
        const GlifoSegmento *x = &a->segmentos[k];
        const GlifoSegmento *y = &b->segmentos[k];
        if (x->tipo != y->tipo) return 0;
        if (fabs(x->destino.x - y->destino.x) > 1e-12 ||
            fabs(x->destino.y - y->destino.y) > 1e-12 ||
            fabs(x->c1.x - y->c1.x) > 1e-12 || fabs(x->c1.y - y->c1.y) > 1e-12 ||
            fabs(x->c2.x - y->c2.x) > 1e-12 || fabs(x->c2.y - y->c2.y) > 1e-12)
            return 0;
    }
    return 1;
}

static uint8_t *lee_fichero(const char *ruta, size_t *n) {
    FILE *f = fopen(ruta, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long tam = ftell(f);
    if (tam <= 0) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *datos = (uint8_t *)malloc((size_t)tam);
    if (!datos) {
        fclose(f);
        return NULL;
    }
    if (fread(datos, 1, (size_t)tam, f) != (size_t)tam) {
        free(datos);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *n = (size_t)tam;
    return datos;
}

static void prueba_rutas(void) {
    RutaGlifo r;
    glifo_inicia(&r);
    Punto a = {0, 0}, b = {10, 0}, c1 = {12, 4}, c2 = {8, 6}, d = {10, 10};
    comprueba(glifo_mover(&r, a) == 0, "mover");
    comprueba(glifo_linea(&r, b) == 0, "línea");
    comprueba(glifo_curva(&r, c1, c2, d) == 0, "curva");
    comprueba(glifo_cerrar(&r) == 0, "cerrar");
    Rect caja = glifo_caja(&r);
    comprueba(caja.x0 <= 0.0 && caja.y0 <= 0.0, "caja: mínimo");
    comprueba(caja.x1 >= 10.0 && caja.y1 >= 10.0, "caja: máximo");
    comprueba(caja.x1 <= 12.0 + 1e-9, "caja: no pasa de los controles");
    glifo_libre(&r);
    comprueba(r.segmentos == NULL && r.n == 0, "ruta libre");
    comprueba(rect_vacio_p(glifo_caja(&r)), "caja vacía");
}

static void prueba_codificaciones(void) {
    comprueba(codificacion_a_unicode("WinAnsiEncoding", 'A') == 'A', "WinAnsi ASCII");
    comprueba(codificacion_a_unicode("WinAnsiEncoding", 0x80) == 0x20AC, "WinAnsi euro");
    comprueba(codificacion_a_unicode("WinAnsiEncoding", 0xA0) == 0x20,
              "WinAnsi espacio duro");
    comprueba(codificacion_a_unicode("WinAnsiEncoding", 0xAD) == 0x2D, "WinAnsi guion");
    comprueba(codificacion_a_unicode("WinAnsiEncoding", 0x81) == -1,
              "WinAnsi sin asignar");
    comprueba(codificacion_a_unicode("MacRomanEncoding", 0xA5) == 0x2022,
              "MacRoman viñeta");
    comprueba(codificacion_a_unicode("MacRomanEncoding", 0xCA) == 0x20,
              "MacRoman espacio");
    comprueba(codificacion_a_unicode("MacRomanEncoding", 0xD2) == 0x201C,
              "MacRoman comilla");
    comprueba(codificacion_a_unicode("StandardEncoding", 0x27) == 0x2019,
              "Standard comilla derecha");
    comprueba(codificacion_a_unicode("StandardEncoding", 0xA9) == 0x27,
              "Standard apóstrofo");
    comprueba(codificacion_a_unicode("StandardEncoding", 0xE1) == 0xC6, "Standard AE");
    comprueba(codificacion_a_unicode("Otra", 65) == -1, "codificación desconocida");
    comprueba(codificacion_a_unicode(NULL, 65) == -1, "codificación nula");
}

static void prueba_estandar14(void) {
    Fuente *h = fuente_estandar14("Helvetica");
    comprueba(h != NULL, "Helvetica");
    if (h) {
        casi_igual(fuente_avance(h, 'A'), 0.667, 1e-9, "avance de A en Helvetica");
        casi_igual(fuente_avance(h, ' '), 0.278, 1e-9, "avance del espacio");
        casi_igual(fuente_avance(h, 0xC1), 0.667, 1e-9, "avance de Á");
        comprueba(fuente_ascendente(h) > 0, "ascendente");
        comprueba(fuente_descendente(h) < 0, "descendente");

        RutaGlifo g;
        Rect gc = rect_vacio();
        comprueba(fuente_glifo(h, 'A', &g, &gc) == 1, "glifo A dibujado");
        comprueba(!rect_vacio_p(gc), "caja del glifo A");
        comprueba(gc.x1 > 0 && gc.y1 > 0, "caja positiva");
        glifo_libre(&g);

        RutaGlifo g2;
        Rect gc2 = rect_vacio();
        comprueba(fuente_glifo_tam(h, 'A', 12.0, &g2, &gc2) == 1, "glifo A a 12 pt");
        casi_igual(gc2.x1, 12 * gc.x1, 0.5, "caja escalada");
        glifo_libre(&g2);

        RutaGlifo g3;
        Rect gc3 = rect_vacio();
        comprueba(fuente_glifo_tam(h, 'A', 12.0, &g3, &gc3) == 1, "caché de A a 12 pt");
        casi_igual(gc3.x1, gc2.x1, 1e-12, "la caché devuelve la misma caja");
        glifo_libre(&g3);

        comprueba(fuente_area_tinta(h, 'A', 12.0) > 0, "área de tinta");
        fuente_libre(h);
    }

    Fuente *co = fuente_estandar14("Courier-Bold");
    comprueba(co != NULL, "Courier-Bold");
    if (co) {
        casi_igual(fuente_avance(co, 'm'), 0.6, 1e-9, "Courier monoespaciada");
        casi_igual(fuente_avance(co, ' '), 0.6, 1e-9, "Courier espacio");
        fuente_libre(co);
    }

    Fuente *t = fuente_estandar14("Times-Italic");
    comprueba(t != NULL, "Times-Italic");
    if (t) {
        casi_igual(fuente_avance(t, 'A'), 0.722, 1e-9, "Times A");
        fuente_libre(t);
    }

    Fuente *z = fuente_estandar14("ZapfDingbats");
    comprueba(z != NULL, "ZapfDingbats");
    if (z) fuente_libre(z);
}

// La caché debe devolver lo mismo esté la consulta en un orden o en otro, y un
// acierto debe coincidir con el cálculo desde cero de una fuente nueva.
static void prueba_cache_orden(void) {
    static const int codigos[] = {'A', 'B', 'C', 'a', 'g', 0xC1, 0x20AC, 0x2E};
    static const double tamanos[] = {7.0, 12.5, 33.0};
    enum { NC = (int)(sizeof codigos / sizeof codigos[0]),
           NT = (int)(sizeof tamanos / sizeof tamanos[0]),
           N = NC * NT };
    Fuente *a = fuente_estandar14("Helvetica");
    Fuente *b = fuente_estandar14("Helvetica");
    comprueba(a != NULL && b != NULL, "dos Helvetica para la caché");
    if (!a || !b) {
        if (a) fuente_libre(a);
        if (b) fuente_libre(b);
        return;
    }
    RutaGlifo referencia[N];
    Rect cajas[N];
    int resultados[N];
    int k = 0;
    for (int t = 0; t < NT; t++)
        for (int c = 0; c < NC; c++) {
            resultados[k] = fuente_glifo_tam(a, codigos[c], tamanos[t], &referencia[k], &cajas[k]);
            comprueba(resultados[k] >= 0, "glifo en orden directo");
            k++;
        }

    // El mismo conjunto en orden inverso: todas son aciertos de caché. Se
    // recorre la secuencia al revés de verdad, para que cada consulta se
    // compare con su propia referencia.
    for (int t = NT - 1; t >= 0; t--)
        for (int c = NC - 1; c >= 0; c--) {
            int k = t * NC + c;
            RutaGlifo r;
            Rect caja;
            int res = fuente_glifo_tam(a, codigos[c], tamanos[t], &r, &caja);
            comprueba(res == resultados[k], "la caché devuelve el mismo resultado");
            comprueba(misma_ruta(&r, &referencia[k]), "la caché devuelve la misma ruta");
            casi_igual(caja.x0, cajas[k].x0, 1e-12, "la caché devuelve la misma caja");
            casi_igual(caja.y1, cajas[k].y1, 1e-12, "la caché devuelve la misma caja y1");
            glifo_libre(&r);
        }

    // Y una fuente nueva, sin caché, calcula lo mismo en cualquier orden.
    for (int t = NT - 1; t >= 0; t--)
        for (int c = NC - 1; c >= 0; c--) {
            int k = t * NC + c;
            RutaGlifo r;
            Rect caja;
            int res = fuente_glifo_tam(b, codigos[c], tamanos[t], &r, &caja);
            comprueba(res == resultados[k], "sin caché el resultado coincide");
            comprueba(misma_ruta(&r, &referencia[k]), "sin caché la ruta coincide");
            glifo_libre(&r);
        }

    for (k = 0; k < N; k++) glifo_libre(&referencia[k]);
    fuente_libre(a);
    fuente_libre(b);
}

// Más consultas que entradas: el anillo expulsa las más antiguas y el índice
// hash debe seguir encontrando el resto y recalcular las expulsadas igual.
static void prueba_cache_expulsion(void) {
    enum { N = 1100, GUARDADAS = 8 };
    Fuente *f = fuente_estandar14("Helvetica");
    comprueba(f != NULL, "Helvetica para la expulsión");
    if (!f) return;
    RutaGlifo guardadas[GUARDADAS];
    Rect cajas[GUARDADAS];
    int resultados[GUARDADAS];
    for (int k = 0; k < N; k++) {
        RutaGlifo r;
        Rect caja;
        double tam = 1.0 + (double)k / 64.0;  // claves distintas al redondear
        int res = fuente_glifo_tam(f, 'A', tam, &r, &caja);
        comprueba(res >= 0, "glifo al llenar la caché");
        if (k < GUARDADAS) {
            guardadas[k] = r;
            cajas[k] = caja;
            resultados[k] = res;
        } else {
            glifo_libre(&r);
        }
    }
    for (int k = 0; k < GUARDADAS; k++) {
        RutaGlifo r;
        Rect caja;
        double tam = 1.0 + (double)k / 64.0;
        int res = fuente_glifo_tam(f, 'A', tam, &r, &caja);
        comprueba(res == resultados[k], "tras expulsar, mismo resultado");
        comprueba(misma_ruta(&r, &guardadas[k]), "tras expulsar, misma ruta");
        casi_igual(caja.x1, cajas[k].x1, 1e-12, "tras expulsar, misma caja");
        glifo_libre(&r);
        glifo_libre(&guardadas[k]);
    }
    fuente_libre(f);
}

// Dos Fuentes equivalentes comparten la sustituta: liberarlas en cualquier
// orden no la libera dos veces (un doble free haría abortar a malloc).
static void prueba_sustituta_compartida(void) {
    Fuente *a = fuente_estandar14("Times-Roman");
    Fuente *b = fuente_estandar14("Times-Roman");
    Fuente *c = fuente_estandar14("Times-Bold");
    comprueba(a != NULL && b != NULL && c != NULL, "tres fuentes estándar");
    if (!a || !b || !c) {
        if (a) fuente_libre(a);
        if (b) fuente_libre(b);
        if (c) fuente_libre(c);
        return;
    }
    RutaGlifo ga, gb, gc, gd;
    Rect ca, cb, cc, cd;
    int ra = fuente_glifo(a, 'A', &ga, &ca);
    int rb = fuente_glifo(b, 'A', &gb, &cb);
    comprueba(ra == rb && ra >= 0, "la sustituta compartida dibuja lo mismo");
    comprueba(misma_ruta(&ga, &gb), "misma ruta con la sustituta compartida");
    casi_igual(ca.x0, cb.x0, 1e-12, "misma caja con la sustituta compartida");
    casi_igual(ca.y1, cb.y1, 1e-12, "misma caja con la sustituta compartida");
    glifo_libre(&ga);
    glifo_libre(&gb);

    int rc = fuente_glifo(b, 'B', &gc, &cc);
    fuente_libre(b);  // suelta un uso: a sigue dibujando con la misma fuente
    int rd = fuente_glifo(a, 'B', &gd, &cd);
    comprueba(rc == rd && rc >= 0, "a dibuja tras soltar b");
    comprueba(misma_ruta(&gc, &gd), "la sustituta sigue viva tras soltar b");
    casi_igual(cc.x1, cd.x1, 1e-12, "misma caja tras soltar b");
    glifo_libre(&gc);
    glifo_libre(&gd);

    fuente_libre(c);
    fuente_libre(a);  // última: aquí se libera la compartida

    // Sin usuarios la entrada se vacía y una fuente nueva la vuelve a cargar.
    Fuente *d = fuente_estandar14("Times-Roman");
    comprueba(d != NULL, "Times-Roman tras liberar las compartidas");
    if (d) {
        RutaGlifo ge;
        Rect ce;
        comprueba(fuente_glifo(d, 'A', &ge, &ce) >= 0, "vuelve a dibujar tras recargar");
        glifo_libre(&ge);
        fuente_libre(d);
    }
}

// La tolerancia del aplanado se acota por abajo: con una Tf minúscula no debe
// llegar a la profundidad máxima (2^18 segmentos por curva).
static void prueba_tolerancia_aplanado(void) {
    Punto p0 = {0, 0}, c1 = {0, 1}, c2 = {1, 1}, p3 = {1, 0};
    RutaGlifo fina, gruesa;
    int n_fina = fuente_prueba_aplanar(p0, c1, c2, p3, 1e-12, &fina);
    int n_gruesa = fuente_prueba_aplanar(p0, c1, c2, p3, 1e-3, &gruesa);
    comprueba(n_fina > 0 && n_gruesa > 0, "aplanado de la curva");
    comprueba(n_fina == n_gruesa, "la tolerancia se acota por abajo");
    comprueba(n_fina <= 4096, "sin explosión de segmentos");
    glifo_libre(&fina);
    glifo_libre(&gruesa);

    // Un punto de control no finito no se subdivide: sale una sola línea.
    Punto malo = {NAN, 0};
    RutaGlifo una;
    comprueba(fuente_prueba_aplanar(p0, malo, c2, p3, 1e-3, &una) == 1,
              "control no finito: una sola línea");
    glifo_libre(&una);
}

// El tope de segmentos corta la ruta con error en vez de crecer sin fin.
static void prueba_tope_segmentos(void) {
    size_t tope = fuente_prueba_segmentos_max();
    comprueba(tope > 0, "tope de segmentos definido");
    RutaGlifo r;
    glifo_inicia(&r);
    Punto p = {0, 0};
    comprueba(glifo_mover(&r, p) == 0, "primer segmento");
    for (;;) {
        if (glifo_linea(&r, p) != 0) break;
    }
    comprueba(r.n == tope, "la ruta se corta en el tope");
    glifo_libre(&r);
}

// El contador de operaciones corta un charstring largo aunque no haya
// profundidad: «0 hmoveto» repetido.
static void prueba_tope_operaciones(void) {
    long tope = fuente_prueba_operaciones_max();
    comprueba(tope > 0, "tope de operaciones definido");
    if (tope <= 0) return;
    size_t n = (size_t)tope * 2 + 64;
    uint8_t *datos = (uint8_t *)malloc(n);
    comprueba(datos != NULL, "memoria para el charstring");
    if (!datos) return;
    for (size_t k = 0; k + 1 < n; k += 2) {
        datos[k] = 139;    // 0
        datos[k + 1] = 22;  // hmoveto
    }
    comprueba(fuente_prueba_t2(datos, n) == -1, "el contador corta la cascada");
    free(datos);
    static const uint8_t corto[] = {139, 22, 139, 22};
    comprueba(fuente_prueba_t2(corto, sizeof corto) == 0, "charstring corto");
}

// Un compuesto que se referencia en exponencial se corta con error, y uno
// normal dibuja: sin fuentes del sistema.
static void prueba_compuesto_acotado(void) {
    size_t segs = 0;
    comprueba(fuente_prueba_compuesto(2, 3, 4, &segs) == 0, "compuesto normal");
    comprueba(segs > 0, "el compuesto normal dibuja");
    // 100 referencias por nivel y 16 niveles son 100^16 sin presupuesto.
    segs = 0;
    comprueba(fuente_prueba_compuesto(16, 100, 0, &segs) == -1, "compuesto acotado");
    comprueba(segs == 0, "nada dibujado al cortarse");
    // Una expansión que además acumula segmentos también se corta.
    comprueba(fuente_prueba_compuesto(4, 100, 20, &segs) == -1,
              "expansión con segmentos acotada");
}

static void prueba_incrustada(void) {
    static const char *const candidatas[] = {
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
        "/System/Library/Fonts/Supplemental/Times New Roman.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
        NULL,
    };
    int probadas = 0;
    for (int k = 0; candidatas[k]; k++) {
        size_t n = 0;
        uint8_t *datos = lee_fichero(candidatas[k], &n);
        if (!datos) continue;
        comprueba(fuente_ttf(datos, 20) == NULL, "fuente truncada rechazada");
        Fuente *f = fuente_ttf(datos, n);
        comprueba(f != NULL, candidatas[k]);
        if (!f) {
            free(datos);
            continue;
        }
        probadas++;
        comprueba(fuente_avance(f, 'A') > 0, "avance de A incrustada");

        RutaGlifo g;
        Rect caja = rect_vacio();
        comprueba(fuente_glifo(f, 'A', &g, &caja) == 1, "glifo A incrustado");
        comprueba(!rect_vacio_p(caja), "caja de A incrustada");
        comprueba(caja.x1 > 0 && caja.x1 < 1.5 && caja.y1 > 0 && caja.y1 < 1.5,
                  "caja de A en em");
        glifo_libre(&g);

        (void)fuente_glifo(f, 0xE9, &g, &caja);  // é: a menudo compuesta
        glifo_libre(&g);
        (void)fuente_glifo(f, 0x1F600, &g, &caja);  // fuera del BMP: no debe romper
        glifo_libre(&g);

        RutaGlifo g2;
        Rect caja2 = rect_vacio();
        comprueba(fuente_glifo_tam(f, 'A', 24.0, &g2, &caja2) == 1, "A incrustada a 24 pt");
        comprueba(caja2.x1 > 1.0, "caja a 24 pt");
        glifo_libre(&g2);

        fuente_libre(f);
        free(datos);
        if (probadas >= 2) break;
    }
    if (probadas == 0) printf("omitido: no hay fuentes del sistema para probar\n");
}

int main(void) {
    prueba_rutas();
    prueba_codificaciones();
    prueba_estandar14();
    prueba_cache_orden();
    prueba_cache_expulsion();
    prueba_sustituta_compartida();
    prueba_tolerancia_aplanado();
    prueba_tope_segmentos();
    prueba_tope_operaciones();
    prueba_compuesto_acotado();
    prueba_incrustada();
    if (fallos) {
        fprintf(stderr, "%d fallo(s)\n", fallos);
        return 1;
    }
    printf("todo bien\n");
    return 0;
}
