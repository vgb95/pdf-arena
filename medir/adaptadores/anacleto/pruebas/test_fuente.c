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
        RutaGlifo gctl;
        Rect gcctl = rect_vacio();
        comprueba(fuente_glifo(h, 0x01, &gctl, &gcctl) == 0, "control sin caja en estándar 14");
        glifo_libre(&gctl);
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

static void t1_cifra(uint8_t *p, size_t n, uint16_t r) {
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)(p[i] ^ (r >> 8));
        r = (uint16_t)(((uint32_t)c + r) * 52845u + 22719u);
        p[i] = c;
    }
}

// Type 1 mínimo: .notdef y /A (cuadrado), eexec en hexadecimal.
static size_t t1_minima(uint8_t *out, size_t cap) {
    static const uint8_t cs_notdef[] = {139, 248, 136, 13, 14};  // 0 500 hsbw endchar
    // 0 700 hsbw; 50 0 rmoveto; 400 0 rlineto; 0 400 rlineto; -400 0 rlineto; close; endchar
    static const uint8_t cs_a[] = {139, 249, 80, 13,  189, 139, 21, 248, 36, 139,
                                   5,   139, 248, 36, 5,   252, 36,  139, 5,  9,
                                   14};

    uint8_t nd[16], ag[32];
    memcpy(nd, "\x01\x02\x03\x04", 4);
    memcpy(nd + 4, cs_notdef, sizeof cs_notdef);
    size_t nnd = 4 + sizeof cs_notdef;
    t1_cifra(nd, nnd, 4330);
    memcpy(ag, "\x05\x06\x07\x08", 4);
    memcpy(ag + 4, cs_a, sizeof cs_a);
    size_t nag = 4 + sizeof cs_a;
    t1_cifra(ag, nag, 4330);

    char claro[256];
    int nc = snprintf(claro, sizeof claro,
                      "%%!PS-AdobeFont-1.0: Tiny\n"
                      "/FontMatrix [0.001 0 0 0.001 0 0] def\n"
                      "currentfile eexec\n");
    if (nc < 0) return 0;

    char priv[768];
    int np = snprintf(priv, sizeof priv,
                      "xxxx"
                      "dup /Private 8 dict dup begin\n"
                      "/lenIV 4 def\n"
                      "/CharStrings 2 dict dup begin\n"
                      "/.notdef %zu RD ",
                      nnd);
    if (np < 0 || (size_t)np + nnd + nag + 32 >= sizeof priv) return 0;
    memcpy(priv + np, nd, nnd);
    np += (int)nnd;
    np += snprintf(priv + np, sizeof priv - (size_t)np, " ND\n/A %zu RD ", nag);
    memcpy(priv + np, ag, nag);
    np += (int)nag;
    np += snprintf(priv + np, sizeof priv - (size_t)np, " ND\nend\nend\n");

    uint8_t eexec[768];
    memcpy(eexec, priv, (size_t)np);
    t1_cifra(eexec, (size_t)np, 55665);

    size_t total = (size_t)nc + (size_t)np * 2;
    if (total > cap) return 0;
    memcpy(out, claro, (size_t)nc);
    static const char hexd[] = "0123456789ABCDEF";
    for (int i = 0; i < np; i++) {
        out[nc + 2 * i] = (uint8_t)hexd[eexec[i] >> 4];
        out[nc + 2 * i + 1] = (uint8_t)hexd[eexec[i] & 15];
    }
    return total;
}

static void prueba_cff_type1_gid(void) {
    static const uint8_t basura[] = {0, 1, 2, 3, 4, 5, 6, 7};
    comprueba(fuente_cff(NULL, 0) == NULL, "CFF nulo");
    comprueba(fuente_cff(basura, sizeof basura) == NULL, "CFF basura");
    comprueba(fuente_type1(NULL, 0) == NULL, "Type1 nulo");
    comprueba(fuente_type1(basura, sizeof basura) == NULL, "Type1 basura");

    Fuente *h = fuente_estandar14("Helvetica");
    comprueba(h != NULL, "Helvetica para GID");
    if (h) {
        RutaGlifo g;
        Rect caja;
        comprueba(fuente_glifo_gid(h, 1, &g, &caja) == 0, "estándar sin GID");
        comprueba(fuente_avance_gid(h, 1) == 1.0, "avance GID sin hmtx");
        fuente_libre(h);
    }

    uint8_t t1[1024];
    size_t n = t1_minima(t1, sizeof t1);
    comprueba(n > 0, "Type1 mínima construida");
    Fuente *f = fuente_type1(t1, n);
    comprueba(f != NULL, "carga Type1 mínima");
    if (!f) return;
    casi_igual(fuente_avance_gid(f, 1), 0.7, 1e-9, "avance Type1 real desde hsbw");
    casi_igual(fuente_avance(f, 'A'), 0.7, 1e-9, "avance Type1 por unicode (no Helvetica)");

    RutaGlifo g, g2, g3;
    Rect caja = rect_vacio(), caja2 = rect_vacio(), caja3 = rect_vacio();
    comprueba(fuente_glifo_gid(f, 1, &g, &caja) == 1, "Type1 GID 1");
    comprueba(!rect_vacio_p(caja), "caja Type1 GID 1");
    comprueba(caja.x1 > 0 && caja.x1 < 1.5 && caja.y1 > 0 && caja.y1 < 1.5, "caja Type1 en em");
    comprueba(fuente_glifo_nombre(f, "A", &g2, &caja2) == 1, "Type1 por nombre A");
    comprueba(misma_ruta(&g, &g2), "nombre A coincide con GID");
    comprueba(fuente_glifo(f, 'A', &g3, &caja3) == 1, "Type1 fuente_glifo('A')");
    comprueba(misma_ruta(&g, &g3), "fuente_glifo('A') coincide con GID");
    glifo_libre(&g);
    glifo_libre(&g2);
    glifo_libre(&g3);
    comprueba(fuente_glifo_gid(f, 0, &g, &caja) == 0, "GID 0 rechazado");
    comprueba(fuente_glifo_nombre(f, "NoExiste", &g, &caja) == 0, "nombre ausente");
    fuente_libre(f);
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

static void pon_u16b(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void pon_u32b(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

// Construye una subtabla cmap formato 4 con pares (u -> gid) ordenados.
static size_t construye_cmap4(uint8_t *out, uint16_t u1, uint16_t g1, uint16_t u2, uint16_t g2) {
    // 3 segmentos: [u1,u1], [u2,u2], [0xFFFF,0xFFFF]
    const int seg = 3;
    const uint16_t len = (uint16_t)(16 + seg * 8);
    memset(out, 0, len);
    pon_u16b(out + 0, 4);
    pon_u16b(out + 2, len);
    pon_u16b(out + 6, (uint16_t)(seg * 2));
    pon_u16b(out + 8, 4);
    pon_u16b(out + 10, 1);
    pon_u16b(out + 12, 2);
    // endCount
    pon_u16b(out + 14, u1);
    pon_u16b(out + 16, u2);
    pon_u16b(out + 18, 0xFFFF);
    // startCount (tras reservedPad en +20)
    pon_u16b(out + 22, u1);
    pon_u16b(out + 24, u2);
    pon_u16b(out + 26, 0xFFFF);
    // idDelta
    pon_u16b(out + 28, (uint16_t)(g1 - u1));
    pon_u16b(out + 30, (uint16_t)(g2 - u2));
    pon_u16b(out + 32, 1);
    // idRangeOffset todos 0
    return len;
}

typedef struct {
    const char *tag;
    const uint8_t *datos;
    size_t len;
} TabSint;

static size_t arma_sfnt(uint8_t *out, const TabSint *tabs, int ntabs) {
    memset(out, 0, 12 + (size_t)ntabs * 16);
    pon_u32b(out, 0x00010000u);
    pon_u16b(out + 4, (uint16_t)ntabs);
    size_t pos = 12 + (size_t)ntabs * 16;
    for (int i = 0; i < ntabs; i++) {
        uint8_t *rec = out + 12 + (size_t)i * 16;
        memcpy(rec, tabs[i].tag, 4);
        pon_u32b(rec + 8, (uint32_t)pos);
        pon_u32b(rec + 12, (uint32_t)tabs[i].len);
        memcpy(out + pos, tabs[i].datos, tabs[i].len);
        pos += tabs[i].len;
        while (pos & 3) out[pos++] = 0;
    }
    return pos;
}

// Construye un TTF mínimo con 3 glifos: 0 vacío, 1 cuadrado pequeño, 2 cuadrado grande.
// modo_cmap: 0 = sin cmap, 1 = solo (3,0) {F001->1, F041->2}, 2 = (3,0) {F001->1, F041->2} + (3,1) {0001->2, 0041->1}
static size_t ttf_sintetico(uint8_t *out, int modo_cmap) {
    uint8_t head[54];
    memset(head, 0, sizeof head);
    pon_u16b(head + 18, 1000);  // upem
    pon_u16b(head + 50, 0);     // loca corta

    uint8_t hhea[36];
    memset(hhea, 0, sizeof hhea);
    pon_u16b(hhea + 4, 800);
    pon_u16b(hhea + 6, (uint16_t)(int16_t)-200);
    pon_u16b(hhea + 34, 3);  // num_hmetrics

    uint8_t maxp[6];
    memset(maxp, 0, sizeof maxp);
    pon_u16b(maxp + 4, 3);  // num_glifos

    uint8_t hmtx[12];
    memset(hmtx, 0, sizeof hmtx);
    pon_u16b(hmtx + 0, 500);
    pon_u16b(hmtx + 4, 600);
    pon_u16b(hmtx + 8, 900);

    // Glifo simple de 4 puntos en curva (cuadrado 0..lado).
    uint8_t glyf[64];
    memset(glyf, 0, sizeof glyf);
    // g1 en 0..24: 0..200
    pon_u16b(glyf + 0, 1);  // ncontornos
    pon_u16b(glyf + 10, 3); // endPts[0]
    glyf[14] = 0x01 | 0x10 | 0x20;         // (0,0)
    glyf[15] = 0x01 | 0x02 | 0x10 | 0x20;  // +x, +0
    glyf[16] = 0x01 | 0x04 | 0x10 | 0x20;  // +0, +y
    glyf[17] = 0x01 | 0x02 | 0x20;         // -x, +0
    glyf[18] = 200;  // x1
    glyf[19] = 200;  // x3
    glyf[20] = 200;  // y2
    // g2 en 24..48: 0..250 (distinto tamaño para distinguir GID 1 vs GID 2)
    memcpy(glyf + 24, glyf, 24);
    glyf[24 + 18] = 250;
    glyf[24 + 19] = 250;
    glyf[24 + 20] = 250;

    uint8_t loca[8];
    pon_u16b(loca + 0, 0);
    pon_u16b(loca + 2, 0);
    pon_u16b(loca + 4, 12);  // 24 / 2
    pon_u16b(loca + 6, 24);  // 48 / 2

    uint8_t cmap[128];
    memset(cmap, 0, sizeof cmap);
    size_t cmap_len = 0;
    if (modo_cmap == 1) {
        pon_u16b(cmap + 2, 1);
        pon_u16b(cmap + 4, 3);
        pon_u16b(cmap + 6, 0);
        pon_u32b(cmap + 8, 12);
        cmap_len = 12 + construye_cmap4(cmap + 12, 0xF001, 1, 0xF041, 2);
    } else if (modo_cmap == 2) {
        pon_u16b(cmap + 2, 2);
        pon_u16b(cmap + 4, 3);
        pon_u16b(cmap + 6, 0);
        pon_u32b(cmap + 8, 20);
        pon_u16b(cmap + 12, 3);
        pon_u16b(cmap + 14, 1);
        size_t l1 = construye_cmap4(cmap + 20, 0xF001, 1, 0xF041, 2);
        pon_u32b(cmap + 16, (uint32_t)(20 + l1));
        size_t l2 = construye_cmap4(cmap + 20 + l1, 0x0001, 2, 0x0041, 1);
        cmap_len = 20 + l1 + l2;
    }

    TabSint tabs[7] = {
        {"glyf", glyf, 48},
        {"head", head, sizeof head},
        {"hhea", hhea, sizeof hhea},
        {"hmtx", hmtx, sizeof hmtx},
        {"loca", loca, sizeof loca},
        {"maxp", maxp, sizeof maxp},
        {"cmap", cmap, cmap_len},
    };
    return arma_sfnt(out, tabs, modo_cmap ? 7 : 6);
}

static void prueba_simbolica_y_sin_cmap(void) {
    uint8_t buf[512];
    size_t n = ttf_sintetico(buf, 1);
    Fuente *f = fuente_ttf(buf, n);
    comprueba(f != NULL, "TTF solo con cmap (3,0)");
    if (f) {
        comprueba(fuente_glifo_por_cod_simbolico(f, 0x01) == 1, "cod simbolico 0x01 -> GID 1");
        comprueba(fuente_glifo_por_cod_simbolico(f, 0x41) == 2, "cod simbolico 0x41 -> GID 2");
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo(f, 0x01, &g, &c) == 1, "glifo 0x01 por (3,0)");
        casi_igual(c.x1, 0.2, 1e-6, "caja GID 1 via (3,0)");
        glifo_libre(&g);
        fuente_establecer_simbolica(f, 1);
        comprueba(fuente_glifo(f, 0x01, &g, &c) == 1, "glifo 0x01 simbolica");
        casi_igual(c.x1, 0.2, 1e-6, "caja GID 1 con flag simbolica");
        glifo_libre(&g);
        fuente_libre(f);
    }

    // TTF con (3,0) y (3,1) distintos: el flag simbolica decide cuál manda.
    n = ttf_sintetico(buf, 2);
    f = fuente_ttf(buf, n);
    comprueba(f != NULL, "TTF dual (3,0)+(3,1)");
    if (f) {
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo(f, 0x01, &g, &c) == 1, "dual no simbolica usa (3,1)");
        casi_igual(c.x1, 0.25, 1e-6, "dual no simbolica -> GID 2");
        glifo_libre(&g);
        fuente_establecer_simbolica(f, 1);
        comprueba(fuente_glifo(f, 0x01, &g, &c) == 1, "dual simbolica usa (3,0)");
        casi_igual(c.x1, 0.2, 1e-6, "dual simbolica -> GID 1");
        glifo_libre(&g);
        comprueba(fuente_glifo_por_cod_simbolico(f, 0x41) == 2, "helper usa (3,0)");
        fuente_libre(f);
    }

    // TTF sin cmap: carga y dibuja por GID.
    n = ttf_sintetico(buf, 0);
    f = fuente_ttf(buf, n);
    comprueba(f != NULL, "TrueType sin cmap carga");
    if (f) {
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo(f, 'A', &g, &c) == 0, "sin cmap: glifo unicode 0");
        comprueba(fuente_glifo_gid(f, 1, &g, &c) == 1, "sin cmap: glifo por GID 1");
        casi_igual(c.x1, 0.2, 1e-6, "sin cmap: caja GID 1");
        glifo_libre(&g);
        casi_igual(fuente_avance_gid(f, 1), 0.6, 1e-9, "sin cmap: avance GID 1");
        fuente_libre(f);
    }
}

static size_t pon_cff_index(uint8_t *out, const uint8_t *const *objs, const size_t *lens, int n) {
    pon_u16b(out, (uint16_t)n);
    if (n == 0) return 2;
    out[2] = 1;  // offSize = 1
    uint8_t off = 1;
    for (int i = 0; i < n; i++) {
        out[3 + i] = off;
        off = (uint8_t)(off + lens[i]);
    }
    out[3 + n] = off;
    size_t pos = 4 + (size_t)n;
    for (int i = 0; i < n; i++) {
        memcpy(out + pos, objs[i], lens[i]);
        pos += lens[i];
    }
    return pos;
}

// CFF mínimo con .notdef, A (cuadrado 0..200), acute (cuadrado 0..50) y
// Aacute hecho con endchar de 4 operandos (50 300 65 194 endchar).
static void prueba_cff_seac(void) {
    uint8_t cff[512];
    memset(cff, 0, sizeof cff);
    // Cabecera CFF (4 bytes)
    cff[0] = 1; cff[1] = 0; cff[2] = 4; cff[3] = 1;
    size_t pos = 4;
    const uint8_t name_obj[] = "T";
    const uint8_t *names[] = {name_obj};
    size_t nlens[] = {1};
    pos += pon_cff_index(cff + pos, names, nlens, 1);

    // Top DICT: rellenar offsets charset (op 15) y CharStrings (op 17) con 1 byte (val + 139)
    size_t top_pos = pos;
    uint8_t top[4] = {139, 15, 139, 17};
    const uint8_t *tops[] = {top};
    size_t tlens[] = {sizeof top};
    pos += pon_cff_index(cff + pos, tops, tlens, 1);

    // String INDEX vacío, Global Subr INDEX vacío
    pos += pon_cff_index(cff + pos, NULL, NULL, 0);
    pos += pon_cff_index(cff + pos, NULL, NULL, 0);

    // Charset formato 0: GID1 = 'A' (SID 34), GID2 = 'acute' (SID 125), GID3 = 'Aacute' (SID 171)
    size_t charset_off = pos;
    cff[pos++] = 0;
    pon_u16b(cff + pos, 34); pos += 2;
    pon_u16b(cff + pos, 125); pos += 2;
    pon_u16b(cff + pos, 171); pos += 2;

    // CharStrings
    static const uint8_t cs_nd[] = {14};
    // A: 0 0 rmoveto 200 0 rlineto 0 200 rlineto -200 0 rlineto endchar
    // En Type 2: 200 = 247, 92; -200 = 251, 92; 0 = 139
    static const uint8_t cs_a[] = {139, 139, 21, 247, 92, 139, 5, 139, 247, 92, 5, 251, 92, 139, 5, 14};
    // acute: 0 0 rmoveto 50 0 rlineto 0 50 rlineto -50 0 rlineto endchar (50=189, -50=89)
    static const uint8_t cs_ac[] = {139, 139, 21, 189, 139, 5, 139, 189, 5, 89, 139, 5, 14};
    // Aacute: adx=50 (189), ady=300 (247, 192), bchar=65 (204), achar=194 (247, 86), endchar (14)
    static const uint8_t cs_aa[] = {189, 247, 192, 204, 247, 86, 14};
    const uint8_t *css[] = {cs_nd, cs_a, cs_ac, cs_aa};
    size_t cslens[] = {sizeof cs_nd, sizeof cs_a, sizeof cs_ac, sizeof cs_aa};
    size_t cs_off = pos;
    pos += pon_cff_index(cff + pos, css, cslens, 4);

    // Parchea offsets en Top DICT (cabecera INDEX de 1 objeto = 5 bytes: datos en top_pos + 5)
    cff[top_pos + 5] = (uint8_t)(charset_off + 139);
    cff[top_pos + 7] = (uint8_t)(cs_off + 139);

    Fuente *f = fuente_cff(cff, pos);
    comprueba(f != NULL, "CFF mínima con seac");
    if (!f) return;
    RutaGlifo g;
    Rect caja = rect_vacio();
    comprueba(fuente_glifo_nombre(f, "Aacute", &g, &caja) == 1, "CFF seac Aacute dibuja");
    casi_igual(caja.x0, 0.0, 1e-6, "seac x0");
    casi_igual(caja.y0, 0.0, 1e-6, "seac y0");
    casi_igual(caja.x1, 0.2, 1e-6, "seac x1 (base A)");
    casi_igual(caja.y1, 0.35, 1e-6, "seac y1 (acento trasladado a y=0.30..0.35)");
    glifo_libre(&g);
    fuente_libre(f);

    // Variante de 5 operandos (ancho + adx + ady + bchar + achar + endchar).
    static const uint8_t cs_aa5[] = {248, 136, 189, 247, 192, 204, 247, 86, 14};
    css[3] = cs_aa5;
    cslens[3] = sizeof cs_aa5;
    pos = cs_off;
    pos += pon_cff_index(cff + pos, css, cslens, 4);
    f = fuente_cff(cff, pos);
    comprueba(f != NULL, "CFF mínima con seac 5 args");
    if (!f) return;
    caja = rect_vacio();
    comprueba(fuente_glifo_nombre(f, "Aacute", &g, &caja) == 1, "CFF seac 5 args dibuja");
    casi_igual(caja.x1, 0.2, 1e-6, "seac 5 args x1");
    casi_igual(caja.y1, 0.35, 1e-6, "seac 5 args y1");
    glifo_libre(&g);
    fuente_libre(f);
}

// CFF no-CID con Private DICT (defaultWidthX=500, nominalWidthX=350),
// un glifo con ancho explícito (350+70=420) y otro con default (500).
static void prueba_cff_anchos_y_unicode(void) {
    uint8_t cff[512];
    memset(cff, 0, sizeof cff);
    cff[0] = 1; cff[1] = 0; cff[2] = 4; cff[3] = 1;
    size_t pos = 4;
    const uint8_t name_obj[] = "W";
    const uint8_t *names[] = {name_obj};
    size_t nlens[] = {1};
    pos += pon_cff_index(cff + pos, names, nlens, 1);

    // Top DICT: charset (op 15, i16), CharStrings (op 17, i16), Private size+off (op 18, i16 i16)
    size_t top_pos = pos;
    uint8_t top[16] = {28, 0, 0, 15, 28, 0, 0, 17, 28, 0, 0, 28, 0, 0, 18};
    const uint8_t *tops[] = {top};
    size_t tlens[] = {15};
    pos += pon_cff_index(cff + pos, tops, tlens, 1);

    pos += pon_cff_index(cff + pos, NULL, NULL, 0);  // String INDEX
    pos += pon_cff_index(cff + pos, NULL, NULL, 0);  // Global Subr INDEX

    // Charset fmt 0: GID1='A' (34), GID2='B' (35), GID3='quoteright' (8)
    size_t charset_off = pos;
    cff[pos++] = 0;
    pon_u16b(cff + pos, 34); pos += 2;
    pon_u16b(cff + pos, 35); pos += 2;
    pon_u16b(cff + pos, 8); pos += 2;

    static const uint8_t cs_nd[] = {14};
    // A: width=70 (209), 0 0 rmoveto 200 0 rlineto 0 200 rlineto -200 0 rlineto endchar
    static const uint8_t cs_a[] = {209, 139, 139, 21, 247, 92, 139, 5, 139, 247, 92, 5, 251, 92, 139, 5, 14};
    // B: sin ancho -> defaultWidthX=500; 0 0 rmoveto 150 0 rlineto 0 150 rlineto -150 0 rlineto endchar
    static const uint8_t cs_b[] = {139, 139, 21, 247, 42, 139, 5, 139, 247, 42, 5, 251, 42, 139, 5, 14};
    // quoteright: width=-50 (89) -> 350-50=300; 0 0 rmoveto 40 0 rlineto 0 80 rlineto -40 0 rlineto endchar
    static const uint8_t cs_q[] = {89, 139, 139, 21, 179, 139, 5, 139, 219, 5, 99, 139, 5, 14};
    const uint8_t *css[] = {cs_nd, cs_a, cs_b, cs_q};
    size_t cslens[] = {sizeof cs_nd, sizeof cs_a, sizeof cs_b, sizeof cs_q};
    size_t cs_off = pos;
    pos += pon_cff_index(cff + pos, css, cslens, 4);

    // Private DICT: defaultWidthX=500 (op 20), nominalWidthX=350 (op 21)
    size_t priv_off = pos;
    static const uint8_t priv[] = {248, 136, 20, 247, 242, 21};
    memcpy(cff + pos, priv, sizeof priv);
    pos += sizeof priv;

    // Parchea Top DICT (cabecera INDEX de 1 objeto = 5 bytes)
    pon_u16b(cff + top_pos + 6, (uint16_t)charset_off);
    pon_u16b(cff + top_pos + 10, (uint16_t)cs_off);
    pon_u16b(cff + top_pos + 14, (uint16_t)sizeof priv);
    pon_u16b(cff + top_pos + 17, (uint16_t)priv_off);

    Fuente *f = fuente_cff(cff, pos);
    comprueba(f != NULL, "CFF con Private DICT");
    if (!f) return;
    comprueba(fuente_es_cff_cid(f) == 0, "CFF no es CID");
    casi_igual(fuente_avance(f, 'A'), 0.42, 1e-9, "CFF ancho real A (nominal+70)");
    casi_igual(fuente_avance(f, 'B'), 0.50, 1e-9, "CFF ancho real B (default)");
    casi_igual(fuente_avance(f, 0x2019), 0.30, 1e-9, "CFF ancho real quoteright (nominal-50)");
    casi_igual(fuente_avance(f, 'Z'), 0.0, 1e-9, "CFF glifo ausente Z -> 0");

    RutaGlifo g;
    Rect c = rect_vacio();
    comprueba(fuente_glifo(f, 'A', &g, &c) == 1, "CFF fuente_glifo('A')");
    casi_igual(c.x1, 0.2, 1e-6, "CFF caja A x1");
    glifo_libre(&g);
    comprueba(fuente_glifo(f, 0x2019, &g, &c) == 1, "CFF fuente_glifo(U+2019)");
    casi_igual(c.y1, 0.08, 1e-6, "CFF caja quoteright y1");
    glifo_libre(&g);
    fuente_libre(f);
}

// CID-keyed CFF con 2 FDs, FDSelect fmt 3 y local Subrs por FD.
static void prueba_cff_cid(void) {
    uint8_t cff[1024];
    memset(cff, 0, sizeof cff);
    cff[0] = 1; cff[1] = 0; cff[2] = 4; cff[3] = 1;
    size_t pos = 4;
    const uint8_t name_obj[] = "C";
    const uint8_t *names[] = {name_obj};
    size_t nlens[] = {1};
    pos += pon_cff_index(cff + pos, names, nlens, 1);

    // Top DICT: ROS (391 392 0 12 30), charset (15), CharStrings (17), FDSelect (12 37), FDArray (12 36)
    size_t top_pos = pos;
    uint8_t top[28] = {
        28, 1, 135, 28, 1, 136, 139, 12, 30,  // ROS (391, 392, 0)
        28, 0, 0, 15,                          // charset
        28, 0, 0, 17,                          // CharStrings
        28, 0, 0, 12, 37,                      // FDSelect
        28, 0, 0, 12, 36,                      // FDArray
    };
    const uint8_t *tops[] = {top};
    size_t tlens[] = {27};
    pos += pon_cff_index(cff + pos, tops, tlens, 1);

    // String INDEX: "Adobe", "Identity"
    const uint8_t s0[] = "Adobe", s1[] = "Identity";
    const uint8_t *strs[] = {s0, s1};
    size_t slens[] = {5, 8};
    pos += pon_cff_index(cff + pos, strs, slens, 2);
    pos += pon_cff_index(cff + pos, NULL, NULL, 0);  // Global Subr INDEX

    // Charset fmt 0: GID1=CID 10, GID2=CID 500
    size_t charset_off = pos;
    cff[pos++] = 0;
    pon_u16b(cff + pos, 10); pos += 2;
    pon_u16b(cff + pos, 500); pos += 2;

    // FDSelect fmt 3: [0..2) -> FD0, [2..3) -> FD1
    size_t fdsel_off = pos;
    cff[pos++] = 3;
    pon_u16b(cff + pos, 2); pos += 2;
    pon_u16b(cff + pos, 0); pos += 2; cff[pos++] = 0;
    pon_u16b(cff + pos, 2); pos += 2; cff[pos++] = 1;
    pon_u16b(cff + pos, 3); pos += 2;

    // CharStrings: GID0=.notdef, GID1 (FD0) llama subr -107 (0), GID2 (FD1) llama subr -107 (0)
    static const uint8_t cs_nd[] = {14};
    // GID1: width delta=50 (189) -> nominal0(400)+50=450; 0 0 rmoveto; -107 callsubr; endchar
    static const uint8_t cs_g1[] = {189, 139, 139, 21, 32, 10, 14};
    // GID2: sin width -> default1=1000; 0 0 rmoveto; -107 callsubr; endchar
    static const uint8_t cs_g2[] = {139, 139, 21, 32, 10, 14};
    const uint8_t *css[] = {cs_nd, cs_g1, cs_g2};
    size_t cslens[] = {sizeof cs_nd, sizeof cs_g1, sizeof cs_g2};
    size_t cs_off = pos;
    pos += pon_cff_index(cff + pos, css, cslens, 3);

    // Local subr FD0: cuadrado 200x200; Local subr FD1: cuadrado 400x400 (en FontMatrix 0.0005 -> 0.2!)
    static const uint8_t subr0[] = {247, 92, 139, 5, 139, 247, 92, 5, 251, 92, 139, 5, 11};
    static const uint8_t subr1[] = {248, 36, 139, 5, 139, 248, 36, 5, 252, 36, 139, 5, 11};

    // Private FD0: default=600, nominal=400, Subrs offset=10 (justo detrás)
    size_t priv0_off = pos;
    static const uint8_t priv0_hdr[] = {248, 236, 20, 248, 36, 21, 149, 19};  // 600, 400, 10 (149)
    memcpy(cff + pos, priv0_hdr, sizeof priv0_hdr);
    pos += sizeof priv0_hdr;
    cff[priv0_off + 6] = (uint8_t)(sizeof priv0_hdr + 139);
    const uint8_t *s0s[] = {subr0};
    size_t s0l[] = {sizeof subr0};
    pos += pon_cff_index(cff + pos, s0s, s0l, 1);

    // Private FD1: default=1000, nominal=0, Subrs offset
    size_t priv1_off = pos;
    static const uint8_t priv1_hdr[] = {250, 124, 20, 145, 19};  // 1000, off
    memcpy(cff + pos, priv1_hdr, sizeof priv1_hdr);
    pos += sizeof priv1_hdr;
    cff[priv1_off + 3] = (uint8_t)(sizeof priv1_hdr + 139);
    const uint8_t *s1s[] = {subr1};
    size_t s1l[] = {sizeof subr1};
    pos += pon_cff_index(cff + pos, s1s, s1l, 1);

    // FDArray: FD0 (sin FontMatrix -> 0.001), FD1 (FontMatrix [0.0005 0 0 0.0005 0 0])
    uint8_t fd0[8] = {28, 0, (uint8_t)(sizeof priv0_hdr), 28, (uint8_t)(priv0_off >> 8),
                      (uint8_t)priv0_off, 18};
    // 0.0005 en nibble real CFF: 0x0A, 0x00, 0x05, 0xFF -> 30 0x0A 0x00 0x05 0xFF
    uint8_t fd1[16] = {
        30, 0x0A, 0x00, 0x05, 0xFF, 139, 139, 139, 139, 139, 12, 7,
        28, 0, (uint8_t)(sizeof priv1_hdr), 28,
    };
    uint8_t fd1_full[20];
    memcpy(fd1_full, fd1, 16);
    fd1_full[16] = (uint8_t)(priv1_off >> 8);
    fd1_full[17] = (uint8_t)priv1_off;
    fd1_full[18] = 18;
    const uint8_t *fds[] = {fd0, fd1_full};
    size_t fdlens[] = {7, 19};
    size_t fda_off = pos;
    pos += pon_cff_index(cff + pos, fds, fdlens, 2);

    // Parchea Top DICT (cabecera INDEX de 1 objeto = 5 bytes)
    pon_u16b(cff + top_pos + 5 + 10, (uint16_t)charset_off);
    pon_u16b(cff + top_pos + 5 + 14, (uint16_t)cs_off);
    pon_u16b(cff + top_pos + 5 + 18, (uint16_t)fdsel_off);
    pon_u16b(cff + top_pos + 5 + 23, (uint16_t)fda_off);

    Fuente *f = fuente_cff(cff, pos);
    comprueba(f != NULL, "CFF CID-keyed carga");
    if (!f) return;
    comprueba(fuente_es_cff_cid(f) == 1, "fuente_es_cff_cid == 1");
    casi_igual(fuente_avance_cid(f, 10), 0.45, 1e-9, "CID 10 ancho FD0 (400+50)*0.001");
    casi_igual(fuente_avance_cid(f, 500), 0.50, 1e-9, "CID 500 ancho FD1 1000*0.0005");
    casi_igual(fuente_avance_cid(f, 999), 0.0, 1e-9, "CID ausente -> 0");

    RutaGlifo g;
    Rect c = rect_vacio();
    comprueba(fuente_glifo_cid(f, 10, &g, &c) == 1, "CID 10 dibuja vía subr FD0");
    casi_igual(c.x1, 0.2, 1e-6, "CID 10 caja x1");
    glifo_libre(&g);
    comprueba(fuente_glifo_cid(f, 500, &g, &c) == 1, "CID 500 dibuja vía subr FD1");
    casi_igual(c.x1, 0.2, 1e-6, "CID 500 caja x1 (400 * 0.0005)");
    glifo_libre(&g);
    comprueba(fuente_glifo_cid(f, 999, &g, &c) == 0, "CID ausente no dibuja");
    fuente_libre(f);
}

// TTF con post v2.0 (sin cmap) y TTF con cmap (1,0) MacRoman formato 6 y formato 0.
static void prueba_post_y_macroman_cmap(void) {
    uint8_t head[54], hhea[36], maxp[6], hmtx[12], glyf[48], loca[8];
    memset(head, 0, sizeof head);
    pon_u16b(head + 18, 1000);
    memset(hhea, 0, sizeof hhea);
    pon_u16b(hhea + 4, 800);
    pon_u16b(hhea + 6, (uint16_t)(int16_t)-200);
    pon_u16b(hhea + 34, 3);
    memset(maxp, 0, sizeof maxp);
    pon_u16b(maxp + 4, 3);
    memset(hmtx, 0, sizeof hmtx);
    pon_u16b(hmtx + 0, 500);
    pon_u16b(hmtx + 4, 600);
    pon_u16b(hmtx + 8, 900);
    memset(glyf, 0, sizeof glyf);
    pon_u16b(glyf + 0, 1);
    pon_u16b(glyf + 10, 3);
    glyf[14] = 0x01 | 0x10 | 0x20;
    glyf[15] = 0x01 | 0x02 | 0x10 | 0x20;
    glyf[16] = 0x01 | 0x04 | 0x10 | 0x20;
    glyf[17] = 0x01 | 0x02 | 0x20;
    glyf[18] = 200; glyf[19] = 200; glyf[20] = 200;
    memcpy(glyf + 24, glyf, 24);
    glyf[24 + 18] = 250; glyf[24 + 19] = 250; glyf[24 + 20] = 250;
    pon_u16b(loca + 0, 0);
    pon_u16b(loca + 2, 0);
    pon_u16b(loca + 4, 12);
    pon_u16b(loca + 6, 24);

    // 1. TTF sin cmap con post v2.0: GID1 = mac[183] ('quoteright' -> U+2019), GID2 = custom "uni00E9"
    uint8_t post[64];
    memset(post, 0, sizeof post);
    pon_u32b(post + 0, 0x00020000u);
    pon_u16b(post + 32, 3);
    pon_u16b(post + 34, 0);    // .notdef
    pon_u16b(post + 36, 183);  // quoteright
    pon_u16b(post + 38, 258);  // custom[0]
    post[40] = 7;
    memcpy(post + 41, "uni00E9", 7);

    TabSint tabs_post[7] = {
        {"glyf", glyf, 48}, {"head", head, sizeof head}, {"hhea", hhea, sizeof hhea},
        {"hmtx", hmtx, sizeof hmtx}, {"loca", loca, sizeof loca}, {"maxp", maxp, sizeof maxp},
        {"post", post, 48},
    };
    uint8_t buf[1024];
    size_t n = arma_sfnt(buf, tabs_post, 7);
    Fuente *f = fuente_ttf(buf, n);
    comprueba(f != NULL, "TTF sin cmap con post v2.0");
    if (f) {
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo(f, 0x2019, &g, &c) == 1, "post v2.0 quoteright U+2019");
        casi_igual(c.x1, 0.2, 1e-6, "post v2.0 GID 1 caja");
        glifo_libre(&g);
        comprueba(fuente_glifo(f, 0x00E9, &g, &c) == 1, "post v2.0 custom uni00E9");
        casi_igual(c.x1, 0.25, 1e-6, "post v2.0 GID 2 caja");
        glifo_libre(&g);
        comprueba(fuente_glifo_nombre(f, "quoteright", &g, &c) == 1, "post v2.0 por nombre");
        casi_igual(c.x1, 0.2, 1e-6, "post v2.0 por nombre caja");
        glifo_libre(&g);
        fuente_libre(f);
    }

    // 2. TTF con solo cmap (1, 0) formato 6: 'A' (65) -> GID1, MacRoman 0xDE (fi = U+FB01) -> GID2
    uint8_t cmap6[360];
    memset(cmap6, 0, sizeof cmap6);
    pon_u16b(cmap6 + 2, 1);
    pon_u16b(cmap6 + 4, 1);  // pid = 1 (Mac)
    pon_u16b(cmap6 + 6, 0);  // eid = 0 (Roman)
    pon_u32b(cmap6 + 8, 12);
    uint16_t first = 65, count = 0xDE - 65 + 1;
    pon_u16b(cmap6 + 12, 6);
    pon_u16b(cmap6 + 14, (uint16_t)(10 + count * 2));
    pon_u16b(cmap6 + 18, first);
    pon_u16b(cmap6 + 20, count);
    pon_u16b(cmap6 + 22, 1);                        // 'A' -> GID 1
    pon_u16b(cmap6 + 22 + (0xDE - first) * 2, 2);   // 0xDE (fi) -> GID 2
    TabSint tabs_c6[7] = {
        {"cmap", cmap6, 12 + 10 + (size_t)count * 2},
        {"glyf", glyf, 48}, {"head", head, sizeof head}, {"hhea", hhea, sizeof hhea},
        {"hmtx", hmtx, sizeof hmtx}, {"loca", loca, sizeof loca}, {"maxp", maxp, sizeof maxp},
    };
    n = arma_sfnt(buf, tabs_c6, 7);
    f = fuente_ttf(buf, n);
    comprueba(f != NULL, "TTF con cmap (1,0) fmt 6");
    if (f) {
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo(f, 'A', &g, &c) == 1, "cmap (1,0) fmt 6 'A'");
        casi_igual(c.x1, 0.2, 1e-6, "cmap (1,0) fmt 6 GID 1");
        glifo_libre(&g);
        comprueba(fuente_glifo(f, 0xFB01, &g, &c) == 1, "cmap (1,0) fmt 6 fi U+FB01");
        casi_igual(c.x1, 0.25, 1e-6, "cmap (1,0) fmt 6 GID 2");
        glifo_libre(&g);
        fuente_libre(f);
    }

    // 3. TTF con solo cmap (1, 0) formato 0
    uint8_t cmap0[274];
    memset(cmap0, 0, sizeof cmap0);
    pon_u16b(cmap0 + 2, 1);
    pon_u16b(cmap0 + 4, 1);
    pon_u16b(cmap0 + 6, 0);
    pon_u32b(cmap0 + 8, 12);
    pon_u16b(cmap0 + 12, 0);
    pon_u16b(cmap0 + 14, 262);
    cmap0[18 + 'A'] = 1;
    cmap0[18 + 0xDE] = 2;
    TabSint tabs_c0[7] = {
        {"cmap", cmap0, sizeof cmap0},
        {"glyf", glyf, 48}, {"head", head, sizeof head}, {"hhea", hhea, sizeof hhea},
        {"hmtx", hmtx, sizeof hmtx}, {"loca", loca, sizeof loca}, {"maxp", maxp, sizeof maxp},
    };
    n = arma_sfnt(buf, tabs_c0, 7);
    f = fuente_ttf(buf, n);
    comprueba(f != NULL, "TTF con cmap (1,0) fmt 0");
    if (f) {
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo(f, 'A', &g, &c) == 1, "cmap (1,0) fmt 0 'A'");
        casi_igual(c.x1, 0.2, 1e-6, "cmap (1,0) fmt 0 GID 1");
        glifo_libre(&g);
        comprueba(fuente_glifo(f, 0xFB01, &g, &c) == 1, "cmap (1,0) fmt 0 fi U+FB01");
        casi_igual(c.x1, 0.25, 1e-6, "cmap (1,0) fmt 0 GID 2");
        glifo_libre(&g);
        fuente_libre(f);
    }
}

static void prueba_agl_y_ttc(void) {
    comprueba(nombre_glifo_a_unicode("aacute") == 0x00E1, "AGL aacute");
    comprueba(nombre_glifo_a_unicode("Alpha") == 0x0391, "AGL Alpha");
    comprueba(nombre_glifo_a_unicode("arrowright") == 0x2192, "AGL arrowright");
    comprueba(nombre_glifo_a_unicode("fi.alt") == 0xFB01, "AGL sufijo .alt");
    comprueba(nombre_glifo_a_unicode("uni00E9") == 0x00E9, "AGL uni00E9");
    comprueba(nombre_glifo_a_unicode("u1F600") == 0x1F600, "AGL u1F600");
    comprueba(nombre_glifo_a_unicode("a19") == 0x2713, "AGL ZapfDingbats a19");
    comprueba(nombre_glifo_a_unicode("NoExiste") == -1, "AGL ausente");

    Fuente *h = fuente_estandar14("Helvetica");
    if (h) {
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo_nombre(h, "alpha", &g, &c) == 1, "Helvetica nombre alpha");
        glifo_libre(&g);
        fuente_libre(h);
    }
    Fuente *sym = fuente_estandar14("Symbol");
    if (sym) {
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo_nombre(sym, "summation", &g, &c) == 1, "Symbol summation");
        glifo_libre(&g);
        fuente_libre(sym);
    }
    Fuente *z = fuente_estandar14("ZapfDingbats");
    if (z) {
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo_nombre(z, "a19", &g, &c) == 1, "ZapfDingbats a19");
        glifo_libre(&g);
        fuente_libre(z);
    }

    Fuente *t = fuente_estandar14("Times-Roman");
    Fuente *tb = fuente_estandar14("Times-Bold");
    Fuente *co = fuente_estandar14("Courier");
    if (t && tb && co) {
        RutaGlifo gt, gtb, gc;
        Rect ct, ctb, cc;
        comprueba(fuente_glifo(t, 'A', &gt, &ct) == 1, "Times-Roman A");
        comprueba(fuente_glifo(tb, 'A', &gtb, &ctb) == 1, "Times-Bold A");
        comprueba(fuente_glifo(co, 'A', &gc, &cc) == 1, "Courier A");
        FILE *ftimes = fopen("/System/Library/Fonts/Times.ttc", "rb");
        if (ftimes) {
            fclose(ftimes);
            comprueba(!misma_ruta(&gt, &gtb), "Times.ttc Bold difiere de Roman");
        }
        glifo_libre(&gt);
        glifo_libre(&gtb);
        glifo_libre(&gc);
    }
    fuente_libre(t);
    fuente_libre(tb);
    fuente_libre(co);

    size_t n = 0;
    uint8_t *datos = lee_fichero("/System/Library/Fonts/Helvetica.ttc", &n);
    if (datos) {
        Fuente *f0 = fuente_ttf_cara(datos, n, 0);
        Fuente *f1 = fuente_ttf_cara(datos, n, 1);
        comprueba(f0 != NULL && f1 != NULL, "Helvetica.ttc caras 0 y 1");
        comprueba(fuente_ttf_cara(datos, n, 99) == NULL, "Helvetica.ttc cara fuera de rango");
        if (f0 && f1) {
            comprueba(fuente_avance(f0, 'A') > 0 && fuente_avance(f1, 'A') > 0, "TTC avances");
            RutaGlifo g0, g1;
            Rect c0, c1;
            comprueba(fuente_glifo(f0, 'A', &g0, &c0) == 1 &&
                          fuente_glifo(f1, 'A', &g1, &c1) == 1,
                      "TTC dibuja caras 0 y 1");
            comprueba(!misma_ruta(&g0, &g1), "TTC cara Bold difiere de Regular");
            glifo_libre(&g0);
            glifo_libre(&g1);
        }
        fuente_libre(f0);
        fuente_libre(f1);
        free(datos);
    }
}

static void prueba_g_digits_cff_enc_y_subr_endchar(void) {
    // 1. /g<digits>, /gid<digits>, /CID+<digits> en TrueType sin post ni cmap.
    uint8_t buf[1024];
    size_t n = ttf_sintetico(buf, 0);
    Fuente *f = fuente_ttf(buf, n);
    comprueba(f != NULL, "g<digits>: TTF sin cmap carga");
    if (f) {
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo_nombre(f, "g1", &g, &c) == 1, "g<digits>: g1 resuelve GID 1");
        casi_igual(c.x1, 0.2, 1e-6, "g<digits>: caja g1");
        glifo_libre(&g);
        comprueba(fuente_glifo_nombre(f, "gid1", &g, &c) == 1, "g<digits>: gid1 resuelve GID 1");
        glifo_libre(&g);
        comprueba(fuente_glifo_nombre(f, "CID+1", &g, &c) == 1, "g<digits>: CID+1 resuelve GID 1");
        glifo_libre(&g);
        comprueba(fuente_glifo_nombre(f, "g999", &g, &c) == 0, "g<digits>: g999 fuera de rango");
        glifo_libre(&g);
        comprueba(fuente_glifo_nombre(f, "g", &g, &c) == 0, "g<digits>: 'g' sin dígitos no es GID");
        glifo_libre(&g);
        comprueba(fuente_glifo_nombre(f, "g1a", &g, &c) == 0, "g<digits>: 'g1a' no es GID");
        glifo_libre(&g);
        fuente_libre(f);
    }

    // 2. CFF con Encoding = 1 (ExpertEncoding, issue8586): código 'a' (97) -> SID 274 (Asmall).
    {
        uint8_t cff[512];
        memset(cff, 0, sizeof cff);
        cff[0] = 1; cff[1] = 0; cff[2] = 4; cff[3] = 1;
        size_t pos = 4;
        const uint8_t name_obj[] = "E";
        const uint8_t *names[] = {name_obj};
        size_t nlens[] = {1};
        pos += pon_cff_index(cff + pos, names, nlens, 1);

        // Top DICT: Encoding=1 (140, 16), charset (op 15), CharStrings (op 17)
        size_t top_pos = pos;
        uint8_t top[6] = {140, 16, 139, 15, 139, 17};
        const uint8_t *tops[] = {top};
        size_t tlens[] = {sizeof top};
        pos += pon_cff_index(cff + pos, tops, tlens, 1);

        pos += pon_cff_index(cff + pos, NULL, NULL, 0);  // String INDEX
        pos += pon_cff_index(cff + pos, NULL, NULL, 0);  // Global Subr INDEX

        // Charset formato 0: GID1 = Asmall (SID 274)
        size_t charset_off = pos;
        cff[pos++] = 0;
        pon_u16b(cff + pos, 274); pos += 2;

        static const uint8_t cs_nd[] = {14};
        static const uint8_t cs_as[] = {139, 139, 21, 247, 92, 139, 5, 139, 247, 92, 5, 251, 92, 139, 5, 14};
        const uint8_t *css[] = {cs_nd, cs_as};
        size_t cslens[] = {sizeof cs_nd, sizeof cs_as};
        size_t cs_off = pos;
        pos += pon_cff_index(cff + pos, css, cslens, 2);

        cff[top_pos + 7] = (uint8_t)(charset_off + 139);
        cff[top_pos + 9] = (uint8_t)(cs_off + 139);

        Fuente *fe = fuente_cff(cff, pos);
        comprueba(fe != NULL, "CFF ExpertEncoding carga");
        if (fe) {
            RutaGlifo g;
            Rect c = rect_vacio();
            comprueba(fuente_glifo_por_cod_simbolico(fe, 'a') == 1,
                      "CFF ExpertEncoding simbolico 'a' -> GID 1");
            comprueba(fuente_glifo(fe, 'a', &g, &c) == 1,
                      "CFF ExpertEncoding respaldo 'a' -> Asmall");
            casi_igual(c.x1, 0.2, 1e-6, "CFF ExpertEncoding caja Asmall");
            glifo_libre(&g);
            fuente_libre(fe);
        }
    }

    // 3. CFF con Encoding personalizado formato 0 (código 42 -> GID 1) y subr que acaba en endchar.
    {
        uint8_t cff[512];
        memset(cff, 0, sizeof cff);
        cff[0] = 1; cff[1] = 0; cff[2] = 4; cff[3] = 1;
        size_t pos = 4;
        const uint8_t name_obj[] = "C";
        const uint8_t *names[] = {name_obj};
        size_t nlens[] = {1};
        pos += pon_cff_index(cff + pos, names, nlens, 1);

        size_t top_pos = pos;
        uint8_t top[6] = {139, 15, 139, 16, 139, 17};
        const uint8_t *tops[] = {top};
        size_t tlens[] = {sizeof top};
        pos += pon_cff_index(cff + pos, tops, tlens, 1);

        // String INDEX: SID 391 = "glifoX"
        const uint8_t s0[] = "glifoX";
        const uint8_t *strs[] = {s0};
        size_t slens[] = {6};
        pos += pon_cff_index(cff + pos, strs, slens, 1);

        // Global Subr 0: dibuja cuadrado 0..100 y termina en endchar (14)
        // 100 = 239, -100 = 39
        static const uint8_t gsub0[] = {139, 139, 21, 239, 139, 5, 139, 239, 5, 39, 139, 5, 14};
        const uint8_t *gsubrs[] = {gsub0};
        size_t gslens[] = {sizeof gsub0};
        pos += pon_cff_index(cff + pos, gsubrs, gslens, 1);

        size_t charset_off = pos;
        cff[pos++] = 0;
        pon_u16b(cff + pos, 391); pos += 2;

        // Encoding formato 0: nCodes=1, code[0]=42 -> GID 1
        size_t enc_off = pos;
        cff[pos++] = 0;
        cff[pos++] = 1;
        cff[pos++] = 42;

        // CharString GID 1: llama gsubr 0 (-107 = 32, callgsubr = 29); si no parase en endchar,
        // dibujaría otra línea hasta x=500.
        static const uint8_t cs_nd[] = {14};
        static const uint8_t cs_g1[] = {32, 29, 248, 136, 139, 5, 14};
        const uint8_t *css[] = {cs_nd, cs_g1};
        size_t cslens[] = {sizeof cs_nd, sizeof cs_g1};
        size_t cs_off = pos;
        pos += pon_cff_index(cff + pos, css, cslens, 2);

        cff[top_pos + 5] = (uint8_t)(charset_off + 139);
        cff[top_pos + 7] = (uint8_t)(enc_off + 139);
        cff[top_pos + 9] = (uint8_t)(cs_off + 139);

        Fuente *fc = fuente_cff(cff, pos);
        comprueba(fc != NULL, "CFF Encoding fmt 0 + gsubr endchar carga");
        if (fc) {
            RutaGlifo g;
            Rect c = rect_vacio();
            comprueba(fuente_glifo(fc, 42, &g, &c) == 1, "CFF Encoding fmt 0 código 42");
            casi_igual(c.x1, 0.1, 1e-6, "CFF endchar en gsubr detiene ejecución del llamante");
            glifo_libre(&g);
            fuente_libre(fc);
        }
    }
}

static void prueba_regresion_afii_post_t2_t1_fi_fl(void) {
    // 1. Nombres cirílicos Adobe Glyph List (afii10017..afii10097).
    comprueba(nombre_glifo_a_unicode("afii10017") == 0x0410, "AGL afii10017 -> А");
    comprueba(nombre_glifo_a_unicode("afii10023") == 0x0401, "AGL afii10023 -> Ё");
    comprueba(nombre_glifo_a_unicode("afii10049") == 0x042F, "AGL afii10049 -> Я");
    comprueba(nombre_glifo_a_unicode("afii10065") == 0x0430, "AGL afii10065 -> а");
    comprueba(nombre_glifo_a_unicode("afii10071") == 0x0451, "AGL afii10071 -> ё");
    comprueba(nombre_glifo_a_unicode("afii10097") == 0x044F, "AGL afii10097 -> я");
    comprueba(nombre_glifo_a_unicode("afii10050") == -1, "AGL afii10050 fuera de subconjunto");

    // 2. Anchos AFM exactos para fi/fl en fuentes estándar 14 (no caer en ®/¯).
    casi_igual(fuente_std14_ancho(0, 174, 0xFB01), 0.500, 1e-9, "Helvetica fi AFM");
    casi_igual(fuente_std14_ancho(0, 175, 0xFB02), 0.500, 1e-9, "Helvetica fl AFM");
    casi_igual(fuente_std14_ancho(1, 174, 0xFB01), 0.611, 1e-9, "Helvetica-Bold fi AFM");
    casi_igual(fuente_std14_ancho(4, 174, 0xFB01), 0.556, 1e-9, "Times-Roman fi AFM");
    casi_igual(fuente_std14_ancho(5, 175, 0xFB02), 0.556, 1e-9, "Times-Bold fl AFM");
    casi_igual(fuente_std14_ancho(6, 174, 0xFB01), 0.500, 1e-9, "Times-Italic fi AFM");

    // 3. TrueType sin cmap con tabla post v1.0 (0x00010000): GID 1 = ".null", GID 3 = "space", etc.
    {
        uint8_t head[54], hhea[36], maxp[6], hmtx[16], glyf[48], loca[10], post[32];
        memset(head, 0, sizeof head);
        pon_u16b(head + 18, 1000);
        memset(hhea, 0, sizeof hhea);
        pon_u16b(hhea + 4, 800);
        pon_u16b(hhea + 6, (uint16_t)(int16_t)-200);
        pon_u16b(hhea + 34, 4);
        memset(maxp, 0, sizeof maxp);
        pon_u16b(maxp + 4, 4);
        memset(hmtx, 0, sizeof hmtx);
        pon_u16b(hmtx + 0, 500);
        pon_u16b(hmtx + 4, 500);
        pon_u16b(hmtx + 8, 500);
        pon_u16b(hmtx + 12, 600);
        memset(glyf, 0, sizeof glyf);
        pon_u16b(glyf + 0, 1);
        pon_u16b(glyf + 10, 3);
        glyf[14] = 0x01 | 0x10 | 0x20;
        glyf[15] = 0x01 | 0x02 | 0x10 | 0x20;
        glyf[16] = 0x01 | 0x04 | 0x10 | 0x20;
        glyf[17] = 0x01 | 0x02 | 0x20;
        glyf[18] = 150; glyf[19] = 150; glyf[20] = 150;
        pon_u16b(loca + 0, 0);
        pon_u16b(loca + 2, 0);
        pon_u16b(loca + 4, 0);
        pon_u16b(loca + 6, 0);
        pon_u16b(loca + 8, 12);
        memset(post, 0, sizeof post);
        pon_u32b(post + 0, 0x00010000u);
        TabSint tabs[7] = {
            {"glyf", glyf, 24}, {"head", head, sizeof head}, {"hhea", hhea, sizeof hhea},
            {"hmtx", hmtx, sizeof hmtx}, {"loca", loca, sizeof loca}, {"maxp", maxp, sizeof maxp},
            {"post", post, sizeof post},
        };
        uint8_t buf[1024];
        size_t n = arma_sfnt(buf, tabs, 7);
        Fuente *f = fuente_ttf(buf, n);
        comprueba(f != NULL, "TTF post v1.0 carga");
        if (f) {
            RutaGlifo g;
            Rect c = rect_vacio();
            comprueba(fuente_glifo_nombre(f, "space", &g, &c) == 1, "TTF post v1.0 space GID 3");
            casi_igual(c.x1, 0.15, 1e-6, "TTF post v1.0 caja GID 3");
            glifo_libre(&g);
            fuente_libre(f);
        }
    }

    // 4. Operadores Type 2 aritméticos / lógicos / almacenamiento / condicionales.
    {
        // (10 + 5) * 2 - 4 = 26 -> div by 2 = 13; put 0, get 0; rmoveto (0, 13); endchar
        // 10=149, 5=144, add=12 10, 2=141, mul=12 24, 4=143, sub=12 11, 2=141, div=12 12,
        // dup=12 27, 0=139, put=12 20, drop=12 18, 0=139, get=12 21, 139=0, exch=12 28,
        // rmoveto=21, endchar=14
        static const uint8_t t2_ops[] = {
            149, 144, 12, 10, 141, 12, 24, 143, 12, 11, 141, 12, 12,
            12, 27, 139, 12, 20, 12, 18, 139, 12, 21,
            140, 140, 12, 3, 12, 5, 139, 12, 15,
            12, 18, 139, 21, 14
        };
        comprueba(fuente_prueba_t2(t2_ops, sizeof t2_ops) == 0, "Type 2 ops aritmética/storage");
    }

    // 5. Type 1 con flex (OtherSubrs 1/2/0) y seac con sbx != 0.
    {
        // subr 0: 3 0 callothersubr pop pop setcurrentpoint return
        static const uint8_t sub0[] = {142, 139, 12, 16, 12, 17, 12, 17, 12, 33, 11};
        // subr 1: 0 1 callothersubr return
        static const uint8_t sub1[] = {139, 140, 12, 16, 11};
        // subr 2: 0 2 callothersubr return
        static const uint8_t sub2[] = {139, 141, 12, 16, 11};
        // /A: hsbw(50, 500); rmoveto(0,0); flex 7 pasos (ref + 2 cúbicas hasta x=250); close; endchar
        // Paso 0: ref (100, 0) -> dx=100, dy=0
        // Paso 1: c1 (50, 20) -> dx=-50, dy=20
        // Paso 2: c2 (80, 40) -> dx=30, dy=20
        // Paso 3: mid (150, 40) -> dx=70, dy=0
        // Paso 4: c3 (200, 40) -> dx=50, dy=0
        // Paso 5: c4 (230, 20) -> dx=30, dy=-20
        // Paso 6: end (250, 0) -> dx=20, dy=-20
        // Finish: 50 250 0 0 callsubr
        static const uint8_t cs_flex[] = {
            189, 248, 136, 13,       // 50 500 hsbw
            139, 139, 21,            // 0 0 rmoveto -> (50, 0)
            140, 10,                 // 1 callsubr (begin flex)
            239, 139, 21, 141, 10,   // ref (150, 0) -> (100, 0) rmoveto, 2 callsubr
            89, 159, 21, 141, 10,    // c1 (-50, 20)
            169, 159, 21, 141, 10,   // c2 (30, 20)
            209, 139, 21, 141, 10,   // mid (70, 0)
            189, 139, 21, 141, 10,   // c3 (50, 0)
            169, 119, 21, 141, 10,   // c4 (30, -20)
            159, 119, 21, 141, 10,   // end (20, -20) -> (300, 0)
            189, 247, 192, 139, 139, 10, // 50 300 0 0 callsubr
            139, 189, 5,             // 0 50 rlineto -> (300, 50) si X/Y no están invertidos
            9, 14
        };
        uint8_t s0[16], s1[16], s2[16], nd[16], af[96];
        memcpy(s0, "\x01\x02\x03\x04", 4); memcpy(s0 + 4, sub0, sizeof sub0); t1_cifra(s0, 4 + sizeof sub0, 4330);
        memcpy(s1, "\x01\x02\x03\x04", 4); memcpy(s1 + 4, sub1, sizeof sub1); t1_cifra(s1, 4 + sizeof sub1, 4330);
        memcpy(s2, "\x01\x02\x03\x04", 4); memcpy(s2 + 4, sub2, sizeof sub2); t1_cifra(s2, 4 + sizeof sub2, 4330);
        static const uint8_t cs_nd[] = {139, 248, 136, 13, 14};
        memcpy(nd, "\x01\x02\x03\x04", 4); memcpy(nd + 4, cs_nd, sizeof cs_nd); t1_cifra(nd, 4 + sizeof cs_nd, 4330);
        memcpy(af, "\x01\x02\x03\x04", 4); memcpy(af + 4, cs_flex, sizeof cs_flex); t1_cifra(af, 4 + sizeof cs_flex, 4330);

        char priv[1024];
        int np = snprintf(priv, sizeof priv,
                          "xxxxdup /Private 8 dict dup begin\n/lenIV 4 def\n/Subrs 3 array\n");
        np += snprintf(priv + np, sizeof priv - (size_t)np, "dup 0 %zu RD ", 4 + sizeof sub0);
        memcpy(priv + np, s0, 4 + sizeof sub0); np += (int)(4 + sizeof sub0);
        np += snprintf(priv + np, sizeof priv - (size_t)np, " ND\ndup 1 %zu RD ", 4 + sizeof sub1);
        memcpy(priv + np, s1, 4 + sizeof sub1); np += (int)(4 + sizeof sub1);
        np += snprintf(priv + np, sizeof priv - (size_t)np, " ND\ndup 2 %zu RD ", 4 + sizeof sub2);
        memcpy(priv + np, s2, 4 + sizeof sub2); np += (int)(4 + sizeof sub2);
        np += snprintf(priv + np, sizeof priv - (size_t)np,
                       " ND\n/CharStrings 2 dict dup begin\n/.notdef %zu RD ", 4 + sizeof cs_nd);
        memcpy(priv + np, nd, 4 + sizeof cs_nd); np += (int)(4 + sizeof cs_nd);
        np += snprintf(priv + np, sizeof priv - (size_t)np, " ND\n/A %zu RD ", 4 + sizeof cs_flex);
        memcpy(priv + np, af, 4 + sizeof cs_flex); np += (int)(4 + sizeof cs_flex);
        np += snprintf(priv + np, sizeof priv - (size_t)np, " ND\nend\nend\n");

        uint8_t eexec[1024];
        memcpy(eexec, priv, (size_t)np);
        t1_cifra(eexec, (size_t)np, 55665);

        uint8_t t1buf[2560];
        int nc = snprintf((char *)t1buf, sizeof t1buf,
                          "%%!PS-AdobeFont-1.0: FlexTest\n"
                          "/FontMatrix [0.001 0 0 0.001 0 0] def\n"
                          "currentfile eexec\n");
        static const char hexd[] = "0123456789ABCDEF";
        for (int i = 0; i < np; i++) {
            t1buf[nc + 2 * i] = (uint8_t)hexd[eexec[i] >> 4];
            t1buf[nc + 2 * i + 1] = (uint8_t)hexd[eexec[i] & 15];
        }
        Fuente *ft1 = fuente_type1(t1buf, (size_t)nc + (size_t)np * 2);
        comprueba(ft1 != NULL, "Type 1 flex carga");
        if (ft1) {
            RutaGlifo g;
            Rect c = rect_vacio();
            comprueba(fuente_glifo_nombre(ft1, "A", &g, &c) == 1, "Type 1 flex dibuja");
            // Exactamente 1 MOVER, 2 CURVA, 1 LINEA, 1 CERRAR (sin saltos ni cierres extra).
            int nm = 0, nc2 = 0, nl = 0, ncl = 0;
            for (size_t i = 0; i < g.n; i++) {
                if (g.segmentos[i].tipo == GLIFO_MOVER) nm++;
                else if (g.segmentos[i].tipo == GLIFO_CURVA) nc2++;
                else if (g.segmentos[i].tipo == GLIFO_LINEA) nl++;
                else if (g.segmentos[i].tipo == GLIFO_CERRAR) ncl++;
            }
            comprueba(nm == 1 && nc2 == 2 && nl == 1 && ncl == 1,
                      "Type 1 flex segmentos exactos");
            casi_igual(c.x0, 0.05, 1e-6, "Type 1 flex x0");
            casi_igual(c.x1, 0.30, 1e-6, "Type 1 flex x1 (setcurrentpoint sin invertir X/Y)");
            casi_igual(c.y1, 0.05, 1e-6, "Type 1 flex y1");
            glifo_libre(&g);
            fuente_libre(ft1);
        }
    }
}

static void prueba_v090(void) {
    // 1. fuente_estilo_sustituta contract.
    comprueba(fuente_estilo_sustituta(NULL) == 0, "estilo_sustituta NULL == 0");
    Fuente *h = fuente_estandar14("Helvetica");
    if (h) {
        int est = fuente_estilo_sustituta(h);
        comprueba(est >= 0 && est <= 3, "estilo_sustituta rango 0..3");
        fuente_libre(h);
    }

    // 2. uni0020 maps to space (0x20).
    comprueba(nombre_glifo_a_unicode("uni0020") == 0x20, "uni0020 -> 0x20");

    // 3. g<4 hex> and G<1..4 hex> on synthetic TTF.
    uint8_t ttf[512];
    size_t nt = ttf_sintetico(ttf, 0);
    Fuente *f = fuente_ttf(ttf, nt);
    comprueba(f != NULL, "v090 ttf carga");
    if (f) {
        RutaGlifo g;
        Rect c = rect_vacio();
        comprueba(fuente_glifo_nombre(f, "g0001", &g, &c) == 1, "g0001 resuelve GID 1");
        glifo_libre(&g);
        comprueba(fuente_glifo_nombre(f, "G1", &g, &c) == 1, "G1 resuelve GID 1");
        glifo_libre(&g);
        comprueba(fuente_estilo_sustituta(f) == 0, "estilo_sustituta TTF == 0");
        fuente_libre(f);
    }

    // 4. Truncated TTF table clamped instead of discarded.
    if (nt > 4) {
        Fuente *ft = fuente_ttf(ttf, nt - 1);
        comprueba(ft != NULL, "v090 ttf truncado 1 byte carga");
        if (ft) fuente_libre(ft);
    }

    // 5. Type 1 with non-zero shear FontMatrix [0.001 0 0.0002 0.001 0 0].
    {
        static const uint8_t cs_nd[] = {139, 248, 136, 13, 14};
        static const uint8_t cs_a[] = {139, 248, 136, 13, 139, 139, 21, 247, 92, 7, 9, 14};
        uint8_t nd[4 + sizeof cs_nd];
        uint8_t ca[4 + sizeof cs_a];
        memset(nd, 0, 4);
        memset(ca, 0, 4);
        memcpy(nd + 4, cs_nd, sizeof cs_nd);
        memcpy(ca + 4, cs_a, sizeof cs_a);
        t1_cifra(nd, sizeof nd, 4330);
        t1_cifra(ca, sizeof ca, 4330);
        uint8_t priv[512];
        int np = snprintf((char *)priv, sizeof priv,
                          "xxxxdup /Private 8 dict dup begin\n/lenIV 4 def\n"
                          "/CharStrings 2 dict dup begin\n/.notdef %zu RD ",
                          sizeof nd);
        memcpy(priv + np, nd, sizeof nd);
        np += (int)sizeof nd;
        np += snprintf((char *)priv + np, sizeof priv - (size_t)np, " ND\n/A %zu RD ",
                       sizeof ca);
        memcpy(priv + np, ca, sizeof ca);
        np += (int)sizeof ca;
        np += snprintf((char *)priv + np, sizeof priv - (size_t)np, " ND\nend\nend\n");
        uint8_t eexec[512];
        memcpy(eexec, priv, (size_t)np);
        t1_cifra(eexec, (size_t)np, 55665);
        uint8_t t1buf[1536];
        int nc = snprintf((char *)t1buf, sizeof t1buf,
                          "%%!PS-AdobeFont-1.0: SlantTest\n"
                          "/FontMatrix [0.001 0 0.0002 0.001 0 0] def\n"
                          "currentfile eexec\n");
        static const char hexd[] = "0123456789ABCDEF";
        for (int i = 0; i < np; i++) {
            t1buf[nc + 2 * i] = (uint8_t)hexd[eexec[i] >> 4];
            t1buf[nc + 2 * i + 1] = (uint8_t)hexd[eexec[i] & 15];
        }
        Fuente *ft1 = fuente_type1(t1buf, (size_t)nc + (size_t)np * 2);
        comprueba(ft1 != NULL, "Type 1 slant FontMatrix carga");
        if (ft1) {
            RutaGlifo g;
            Rect c = rect_vacio();
            comprueba(fuente_glifo_nombre(ft1, "A", &g, &c) == 1, "Type 1 slant dibuja");
            // x' = 0.001 * 0 + 0.0002 * 200 = 0.04 (sheared right at top).
            casi_igual(c.x1, 0.04, 1e-6, "Type 1 slant aplica fm[2]");
            glifo_libre(&g);
            fuente_libre(ft1);
        }
    }
}

static void prueba_gid_canonico(void) {
    uint8_t head[54];
    memset(head, 0, sizeof head);
    pon_u16b(head + 18, 1000);
    pon_u16b(head + 50, 0);  // loca corta

    uint8_t hhea[36];
    memset(hhea, 0, sizeof hhea);
    pon_u16b(hhea + 4, 800);
    pon_u16b(hhea + 6, (uint16_t)(int16_t)-200);
    pon_u16b(hhea + 34, 4);

    uint8_t maxp[6];
    memset(maxp, 0, sizeof maxp);
    pon_u16b(maxp + 4, 4);  // 4 glifos: GID 1 y GID 3 comparten slice (0, 24)

    uint8_t hmtx[16];
    memset(hmtx, 0, sizeof hmtx);
    pon_u16b(hmtx + 0, 500);
    pon_u16b(hmtx + 4, 600);
    pon_u16b(hmtx + 8, 600);
    pon_u16b(hmtx + 12, 600);

    uint8_t glyf[24];
    memset(glyf, 0, sizeof glyf);
    pon_u16b(glyf + 0, 1);
    pon_u16b(glyf + 10, 3);
    glyf[14] = 0x01 | 0x10 | 0x20;
    glyf[15] = 0x01 | 0x02 | 0x10 | 0x20;
    glyf[16] = 0x01 | 0x04 | 0x10 | 0x20;
    glyf[17] = 0x01 | 0x02 | 0x20;
    glyf[18] = 200;
    glyf[19] = 200;
    glyf[20] = 200;

    uint8_t loca[10];
    pon_u16b(loca + 0, 0);
    pon_u16b(loca + 2, 0);
    pon_u16b(loca + 4, 12);  // GID 1: (0, 24)
    pon_u16b(loca + 6, 0);
    pon_u16b(loca + 8, 12);  // GID 3: (0, 24)

    TabSint tabs[6] = {
        {"glyf", glyf, sizeof glyf},
        {"head", head, sizeof head},
        {"hhea", hhea, sizeof hhea},
        {"hmtx", hmtx, sizeof hmtx},
        {"loca", loca, sizeof loca},
        {"maxp", maxp, sizeof maxp},
    };
    uint8_t ttf[512];
    size_t nt = arma_sfnt(ttf, tabs, 6);
    Fuente *f = fuente_ttf(ttf, nt);
    comprueba(f != NULL, "gid_canonico ttf carga");
    if (!f) return;
    int c1 = fuente_gid_canonico(f, 1);
    int c3 = fuente_gid_canonico(f, 3);
    comprueba(c1 == 1 && c3 == c1, "gid_canonico agrupa GIDs con igual loca (o1, o2)");
    RutaGlifo g1, g3;
    Rect r1 = rect_vacio(), r3 = rect_vacio();
    comprueba(fuente_glifo_gid(f, 1, &g1, &r1) == 1, "gid_canonico GID 1 dibuja");
    comprueba(fuente_glifo_gid(f, 3, &g3, &r3) == 1, "gid_canonico GID 3 dibuja");
    comprueba(g1.n == g3.n, "gid_canonico mismos segmentos");
    glifo_libre(&g1);
    glifo_libre(&g3);
    fuente_libre(f);
}

static void prueba_symbol_encoding(void) {
    comprueba(codificacion_a_unicode("SymbolEncoding", 'A') == 0x0391, "SymbolEncoding A -> Alpha");
    comprueba(codificacion_a_unicode("SymbolEncoding", 'G') == 0x0393, "SymbolEncoding G -> Gamma");
    comprueba(codificacion_a_unicode("SymbolEncoding", 'W') == 0x03A9, "SymbolEncoding W -> Omega");
    comprueba(codificacion_a_unicode("SymbolEncoding", 'a') == 0x03B1, "SymbolEncoding a -> alpha");
    comprueba(codificacion_a_unicode("SymbolEncoding", 'w') == 0x03C9, "SymbolEncoding w -> omega");

    Fuente *sym = fuente_estandar14("Symbol");
    Fuente *helv = fuente_estandar14("Helvetica");
    comprueba(sym != NULL, "Symbol estandar14 carga");
    if (sym) {
        RutaGlifo gg, gw, gh;
        Rect cg = rect_vacio(), cw = rect_vacio(), ch = rect_vacio();
        comprueba(fuente_glifo(sym, 'G', &gg, &cg) == 1 && cg.x1 > cg.x0, "Symbol 'G' contorno");
        comprueba(fuente_glifo(sym, 'W', &gw, &cw) == 1 && cw.x1 > cw.x0, "Symbol 'W' contorno");
        if (helv && fuente_glifo(helv, 'G', &gh, &ch) == 1) {
            comprueba(!misma_ruta(&gg, &gh), "Symbol 'G' (Gamma) difiere de Helvetica 'G'");
            glifo_libre(&gh);
        }
        glifo_libre(&gg);
        glifo_libre(&gw);
        fuente_libre(sym);
    }
    fuente_libre(helv);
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
    prueba_cff_type1_gid();
    prueba_simbolica_y_sin_cmap();
    prueba_cff_seac();
    prueba_cff_anchos_y_unicode();
    prueba_cff_cid();
    prueba_post_y_macroman_cmap();
    prueba_agl_y_ttc();
    prueba_g_digits_cff_enc_y_subr_endchar();
    prueba_regresion_afii_post_t2_t1_fi_fl();
    prueba_incrustada();
    prueba_v090();
    prueba_gid_canonico();
    prueba_symbol_encoding();
    if (fallos) {
        fprintf(stderr, "%d fallo(s)\n", fallos);
        return 1;
    }
    printf("todo bien\n");
    return 0;
}
