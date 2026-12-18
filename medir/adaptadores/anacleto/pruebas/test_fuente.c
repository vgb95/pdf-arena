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
    prueba_incrustada();
    if (fallos) {
        fprintf(stderr, "%d fallo(s)\n", fallos);
        return 1;
    }
    printf("todo bien\n");
    return 0;
}
