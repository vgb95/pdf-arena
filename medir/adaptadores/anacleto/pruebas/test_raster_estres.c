// Pruebas de estrés y de propiedades del rasterizador de Anacleto.
//
// Se compila y ejecuta con:
//   cc -std=c11 -Wall -Wextra -O2 -I include -I src pruebas/test_raster_estres.c src/raster.c -lm -o prueba_raster_estres
//   ./prueba_raster_estres
//
// Cubre lo que test_raster.c no intenta por tamaño o por forma:
// - un camino de 1 M de segmentos y otro de 50 000 subcaminos: tiempo
//   acotado, área razonable, resultado repetible y memoria que no crece;
// - fuzz con semilla fija: polígonos de hasta 10 000 vértices contra una
//   referencia ingenua (muestreo 4×4 por píxel), con tolerancia explícita;
// - trazos de menos de 0,1 px y guiones de periodo subpíxel: el alfa total no
//   se dispara y no aparecen NaN ni infinitos;
// - bandas de 1, 2, 8 y 17 filas contra el rango completo, byte a byte;
// - matrices degeneradas, anchos negativos o enormes y rangos de filas vacíos
//   o fuera de límites: no se cae;
// - lienzos con paso de fila mayor que el ancho: el relleno no toca el hueco.
//
// Sin frameworks: main devuelve 0 si todo pasa. La memoria se mide con
// getrusage cuando el sistema lo tiene (macOS y Linux); si no, se omite y se
// avisa. Las fugas finas quedan para ASan o valgrind.
#include "raster.h"

#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__) || defined(__linux__)
#include <sys/resource.h>
#define CON_MEMORIA 1
#else
#define CON_MEMORIA 0
#endif

// Detección portable de AddressSanitizer: GCC define __SANITIZE_ADDRESS__ y
// Clang responde a __has_feature(address_sanitizer). ASan retiene en
// cuarentena los búferes liberados, así que el pico de RSS entre pasadas no
// mide fugas; bajo ASan se omite esa comprobación (LeakSanitizer las revisa al
// salir).
#if defined(__SANITIZE_ADDRESS__)
#define EN_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define EN_ASAN 1
#endif
#endif

static int fallos;
static int comprobaciones;

// ---------------------------------------------------------------- registro

// Registra una comprobación booleana con un mensaje fijo.
static void comprueba(int condicion, const char *que) {
    comprobaciones++;
    if (!condicion) {
        fallos++;
        printf("FALLO: %s\n", que);
    }
}

// Igual, pero con un mensaje con formato para incluir cifras.
static void comprueba_formato(int condicion, const char *formato, ...) {
    comprobaciones++;
    if (condicion) return;
    fallos++;
    char mensaje[256];
    va_list ap;
    va_start(ap, formato);
    vsnprintf(mensaje, sizeof mensaje, formato, ap);
    va_end(ap);
    printf("FALLO: %s\n", mensaje);
}

// ------------------------------------------------------------------ azar

// xorshift32: secuencia fija y reproducible.
static uint32_t azar(uint32_t *x) {
    uint32_t v = *x;
    v ^= v << 13;
    v ^= v >> 17;
    v ^= v << 5;
    *x = v;
    return v;
}

// Uniforme en [0, 1).
static double azar01(uint32_t *x) { return (double)(azar(x) >> 8) / 16777216.0; }

// Uniforme en [a, b).
static double azar_rango(uint32_t *x, double a, double b) { return a + (b - a) * azar01(x); }

// ---------------------------------------------------------------- lienzos

// Píxel de un lienzo U8 (RGBA premultiplicado, 4 bytes), respetando el paso.
static const uint8_t *pixel(const Lienzo *l, int x, int y) {
    return lienzo_datos_const(l) + (size_t)y * (size_t)lienzo_paso(l) + (size_t)x * 4;
}

// Píxel de un lienzo F32 (4 floats), respetando el paso.
static const float *pixel_float(const Lienzo *l, int x, int y) {
    return (const float *)(lienzo_datos_const(l) + (size_t)y * (size_t)lienzo_paso(l)) +
           (size_t)x * 4;
}

static long suma_alfa_u8(const Lienzo *l) {
    long suma = 0;
    for (int y = 0; y < lienzo_alto(l); y++)
        for (int x = 0; x < lienzo_ancho(l); x++) suma += pixel(l, x, y)[3];
    return suma;
}

static double suma_alfa_f32(const Lienzo *l) {
    double suma = 0;
    for (int y = 0; y < lienzo_alto(l); y++)
        for (int x = 0; x < lienzo_ancho(l); x++) suma += pixel_float(l, x, y)[3];
    return suma;
}

// Todos los valores del lienzo F32 finitos y en rango (0..1 con holgura).
static int lienzo_f32_sano(const Lienzo *l) {
    for (int y = 0; y < lienzo_alto(l); y++) {
        for (int x = 0; x < lienzo_ancho(l); x++) {
            const float *q = pixel_float(l, x, y);
            for (int k = 0; k < 4; k++)
                if (!isfinite(q[k]) || q[k] < -1e-3f || q[k] > 1.001f) return 0;
        }
    }
    return 1;
}

// Dos lienzos con las mismas dimensiones, formato, paso y contenido.
static int lienzos_iguales(const Lienzo *a, const Lienzo *b) {
    if (lienzo_ancho(a) != lienzo_ancho(b) || lienzo_alto(a) != lienzo_alto(b) ||
        lienzo_paso(a) != lienzo_paso(b) || lienzo_formato(a) != lienzo_formato(b))
        return 0;
    size_t bytes = (size_t)lienzo_paso(a) * (size_t)lienzo_alto(a);
    return memcmp(lienzo_datos_const(a), lienzo_datos_const(b), bytes) == 0;
}

// Pico de memoria residente del proceso en KB, o -1 si no se puede medir.
static long memoria_pico_kb(void) {
#if CON_MEMORIA
    struct rusage uso;
    if (getrusage(RUSAGE_SELF, &uso) != 0) return -1;
#if defined(__APPLE__)
    return (long)(uso.ru_maxrss / 1024);  // macOS lo da en bytes
#else
    return (long)uso.ru_maxrss;  // Linux lo da en KB
#endif
#else
    return -1;
#endif
}

// ------------------------------------------------------ caminos enormes

// Peine de `dientes` triángulos de altura 1: cada diente son dos segmentos que
// no se cruzan dentro de una fila. El área total es ancho/2 píxeles.
static void ruta_peine(Ruta *r, int ancho, int dientes) {
    double paso = (double)ancho / (double)dientes;
    ruta_mover(r, 0, 32);
    for (int i = 0; i < dientes; i++) {
        double x = paso * (double)i;
        ruta_linea(r, x, 31);
        ruta_linea(r, x + paso, 32);
    }
    ruta_cerrar(r);
}

// Un millón de segmentos en un camino único, dos pasadas: tiempo, área,
// repetibilidad y crecimiento de memoria entre pasadas.
static void prueba_camino_enorme(void) {
    const int ancho = 128, alto = 64;
    const int dientes = 500000;  // 1 M de segmentos
    Lienzo *l = lienzo_nuevo(ancho, alto);
    Pintor *p = pintor_nuevo(l);
    comprueba(l != NULL && p != NULL, "camino enorme: lienzo y pintor");
    if (!l || !p) {
        pintor_libre(p);
        lienzo_libre(l);
        return;
    }

    long pico_antes = -1;
    long suma_antes = -1;
    int repetible = 1;
    double t0 = ahora();
    for (int rep = 0; rep < 2; rep++) {
        lienzo_borrar(l);
        Ruta *r = ruta_nueva();
        ruta_peine(r, ancho, dientes);
        comprueba(!ruta_rota(r), "camino enorme: la ruta de 1 M de segmentos no se trunca");
        pintor_rellenar(p, r, REGLA_NO_NULA);
        ruta_libre(r);
        long suma = suma_alfa_u8(l);
        if (suma_antes >= 0 && suma != suma_antes) repetible = 0;
        suma_antes = suma;
        if (rep == 0) pico_antes = memoria_pico_kb();
    }
    double dt = ahora() - t0;
    long pico_despues = memoria_pico_kb();

    comprueba_formato(dt / 2.0 < 15.0, "camino enorme: %.2f s por pasada de 1 M de segmentos",
                      dt / 2.0);
    comprueba(repetible, "camino enorme: dos pasadas dan el mismo resultado");
    comprueba_formato(labs(suma_antes - 64L * 255L) <= 64L * 255L / 10L,
                      "camino enorme: alfa total %ld, esperado %ld ±10%%", suma_antes,
                      64L * 255L);
#ifdef EN_ASAN
    // La cuarentena de ASan retiene los búferes liberados de la pasada 1, así
    // que el pico de RSS entre pasadas no mide una fuga real: se omite.
    // LeakSanitizer comprueba las fugas al terminar.
    (void)pico_antes;
    (void)pico_despues;
    printf("  camino enorme: memoria entre pasadas no se comprueba con ASan "
           "(cuarentena); LeakSanitizer revisa las fugas\n");
#else
    if (pico_antes >= 0 && pico_despues >= 0) {
        comprueba_formato(pico_despues - pico_antes <= 32768L,
                          "camino enorme: la memoria crece %ld KB entre pasadas (tope 32 MB)",
                          pico_despues - pico_antes);
    } else {
        printf("  (memoria no medible en este sistema: las fugas finas, con ASan/valgrind)\n");
    }
#endif
    printf("  camino enorme: %.2f s por pasada, alfa %ld\n", dt / 2.0, suma_antes);

    pintor_libre(p);
    lienzo_libre(l);
}

// 50 000 subcaminos (triángulos sueltos) en una sola ruta.
static void prueba_muchos_subcaminos(void) {
    const int ancho = 96, alto = 96;
    const int subcaminos = 50000;
    Lienzo *l = lienzo_nuevo(ancho, alto);
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();
    comprueba(l != NULL && p != NULL && r != NULL, "muchos subcaminos: objetos");
    if (!l || !p || !r) {
        ruta_libre(r);
        pintor_libre(p);
        lienzo_libre(l);
        return;
    }

    uint32_t semilla = 0x51ab3u;
    double t0 = ahora();
    for (int i = 0; i < subcaminos; i++) {
        double x = azar_rango(&semilla, 0, ancho - 2);
        double y = azar_rango(&semilla, 0, alto - 2);
        ruta_mover(r, x, y);
        ruta_linea(r, x + 1.5, y + 0.25);
        ruta_linea(r, x + 0.25, y + 1.5);
        ruta_cerrar(r);
    }
    pintor_rellenar(p, r, REGLA_NO_NULA);
    double dt = ahora() - t0;
    long suma = suma_alfa_u8(l);
    long tope = (long)ancho * alto * 255;

    comprueba_formato(dt < 15.0, "muchos subcaminos: %.1f s para %d subcaminos", dt, subcaminos);
    comprueba(!ruta_rota(r), "muchos subcaminos: la ruta no se trunca");
    comprueba(suma > 0 && suma <= tope, "muchos subcaminos: el alfa no se dispara");
    comprueba(suma > tope / 2, "muchos subcaminos: cubre buena parte del lienzo");
    printf("  muchos subcaminos: %.2f s, alfa %ld de %ld\n", dt, suma, tope);

    // DIAGNÓSTICO TEMPORAL: los mismos triángulos en tandas de 100 (ruta
    // pequeña: camino directo, sin caché de aplanado) frente a la ruta única.
    lienzo_borrar(l);
    uint32_t semilla2 = 0x51ab3u;
    for (int i = 0; i < subcaminos; i += 100) {
        Ruta *tanda = ruta_nueva();
        for (int j = i; j < i + 100 && j < subcaminos; j++) {
            double x = azar_rango(&semilla2, 0, ancho - 2);
            double y = azar_rango(&semilla2, 0, alto - 2);
            ruta_mover(tanda, x, y);
            ruta_linea(tanda, x + 1.5, y + 0.25);
            ruta_linea(tanda, x + 0.25, y + 1.5);
            ruta_cerrar(tanda);
        }
        pintor_rellenar(p, tanda, REGLA_NO_NULA);
        ruta_libre(tanda);
    }
    printf("  muchos subcaminos directo: alfa %ld de %ld\n", suma_alfa_u8(l), tope);

    ruta_libre(r);
    pintor_libre(p);
    lienzo_libre(l);
}

// ------------------------------------------------------------------ fuzz

// Cobertura 0..16 del píxel (x, y): referencia ingenua que muestrea 4×4 puntos
// por píxel y calcula el devanado con el algoritmo clásico, sin optimizar.
static int referencia_pixel(const Punto *v, int n, int x, int y, ReglaRelleno regla) {
    int dentro = 0;
    for (int sy = 0; sy < 4; sy++) {
        for (int sx = 0; sx < 4; sx++) {
            double px = (double)x + ((double)sx + 0.5) / 4.0;
            double py = (double)y + ((double)sy + 0.5) / 4.0;
            int devanado = 0;
            for (int i = 0; i < n; i++) {
                Punto a = v[i];
                Punto b = v[(i + 1) % n];
                if ((a.y > py) != (b.y > py)) {
                    double xc = a.x + (py - a.y) * (b.x - a.x) / (b.y - a.y);
                    if (xc > px) devanado += a.y < b.y ? 1 : -1;
                }
            }
            int muestra_dentro = regla == REGLA_NO_NULA ? devanado != 0 : (devanado % 2) != 0;
            if (muestra_dentro) dentro++;
        }
    }
    return dentro;
}

// 40 polígonos pseudoaleatorios (uno de 10 000 vértices) contra la referencia.
// Tolerancias, en cobertura (0..1) y medidas sobre el alfa de 8 bits:
// - dispersos: cada píxel a menos de 7/8, media menor que 1/16 del píxel y
//   área total al 20 % más 1 000 (unos 4 px²);
// - el denso: la referencia 4×4 no puede ser precisa cuando miles de aristas
//   cruzan cada píxel, así que se pide 15/16 por píxel, media menor que 1/4 y
//   área al 25 %.
// La tolerancia no es cero porque la referencia muestrea 16 puntos y el
// rasterizador integra el área exacta: en los píxeles que corta un borde
// discrepan por construcción.
static void prueba_fuzz_poligonos(void) {
    uint32_t semilla = 0x2f1c9d3u;
    const int casos = 40;
    double t0 = ahora();
    for (int caso = 0; caso < casos; caso++) {
        int denso = caso == 7;
        int n = denso ? 10000 : 3 + (int)(azar(&semilla) % 30);
        int ancho = denso ? 48 : 24;
        int alto = ancho;
        Punto *v = malloc((size_t)n * sizeof *v);
        if (!v) {
            comprueba(0, "fuzz: sin memoria para el polígono");
            return;
        }
        double margen = (!denso && caso % 3 == 0) ? 6.0 : 0.0;
        for (int i = 0; i < n; i++) {
            v[i].x = azar_rango(&semilla, -margen, (double)ancho + margen);
            v[i].y = azar_rango(&semilla, -margen, (double)alto + margen);
        }

        Lienzo *l = lienzo_nuevo(ancho, alto);
        Pintor *p = pintor_nuevo(l);
        Ruta *r = ruta_nueva();
        ruta_mover(r, v[0].x, v[0].y);
        for (int i = 1; i < n; i++) ruta_linea(r, v[i].x, v[i].y);
        ruta_cerrar(r);
        ReglaRelleno regla = (caso & 1) ? REGLA_PAR_IMPAR : REGLA_NO_NULA;
        pintor_rellenar(p, r, regla);

        int maxdif = 0;
        long suma_dif = 0, suma_ref = 0, suma_lib = 0;
        for (int y = 0; y < alto; y++) {
            for (int x = 0; x < ancho; x++) {
                int ref = referencia_pixel(v, n, x, y, regla) * 255 / 16;
                int alfa = pixel(l, x, y)[3];
                int dif = alfa > ref ? alfa - ref : ref - alfa;
                if (dif > maxdif) maxdif = dif;
                suma_dif += dif;
                suma_ref += ref;
                suma_lib += alfa;
            }
        }
        double media = (double)suma_dif / (double)(ancho * alto);
        if (caso <= 1) {
            printf("diag fuzz %d: n=%d regla=%d suma lib %ld ref %ld\n", caso, n,
                   (int)regla, suma_lib, suma_ref);
            for (int y = 0; y < alto; y++)
                for (int x = 0; x < ancho; x++) {
                    int ref = referencia_pixel(v, n, x, y, regla) * 255 / 16;
                    int alfa = pixel(l, x, y)[3];
                    if (abs(alfa - ref) > 200) {
                        int fino = 0;
                        for (int sy = 0; sy < 16; sy++)
                            for (int sx = 0; sx < 16; sx++) {
                                double px = x + ((double)sx + 0.5) / 16.0;
                                double py = y + ((double)sy + 0.5) / 16.0;
                                int dev = 0;
                                for (int i = 0; i < n; i++) {
                                    Punto a = v[i], b = v[(i + 1) % n];
                                    if ((a.y > py) != (b.y > py)) {
                                        double xc = a.x + (py - a.y) * (b.x - a.x) / (b.y - a.y);
                                        if (xc > px) dev += a.y < b.y ? 1 : -1;
                                    }
                                }
                                if (regla == REGLA_NO_NULA ? dev != 0 : (dev % 2) != 0) fino++;
                            }
                        printf("  (%d,%d) alfa %d ref4 %d ref16 %d\n", x, y, alfa, ref,
                               fino * 255 / 256);
                    }
                }
        }
        long tol_total = denso ? suma_ref / 4 : suma_ref / 5 + 1000;
        int tol_max = denso ? 240 : 224;
        double tol_media = denso ? 64.0 : 16.0;
        comprueba_formato(maxdif <= tol_max, "fuzz %d (n=%d, %s): diferencia máxima %d > %d",
                          caso, n, regla == REGLA_NO_NULA ? "no nula" : "par-impar", maxdif,
                          tol_max);
        comprueba_formato(media <= tol_media, "fuzz %d (n=%d): media de diferencia %.1f > %.1f",
                          caso, n, media, tol_media);
        comprueba_formato(labs(suma_lib - suma_ref) <= tol_total,
                          "fuzz %d (n=%d): área %ld frente a la referencia %ld (tope %ld)",
                          caso, n, suma_lib, suma_ref, tol_total);

        ruta_libre(r);
        pintor_libre(p);
        lienzo_libre(l);
        free(v);
    }
    double dt = ahora() - t0;
    comprueba_formato(dt < 60.0, "fuzz: %.1f s, demasiado lento", dt);
    printf("  fuzz: %d polígonos en %.2f s\n", casos, dt);
}

// ------------------------------------------------- trazos finísimos

// Trazos de menos de 0,1 px y guiones de periodo subpíxel: el alfa total debe
// quedar cerca del área geométrica (largo × ancho × proporción encendida) y no
// aparecer NaN ni infinitos.
static void prueba_trazos_finisimos(void) {
    const int ancho = 200, alto = 40;
    const double largo = 180;
    Lienzo *l = lienzo_nuevo_float(ancho, alto);
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();
    ruta_mover(r, 10, 20);
    ruta_linea(r, 190, 20);

    const double anchos[] = {0.01, 0.05, 0.099, 1e-6};
    const int exige_area[] = {1, 1, 1, 0};
    for (size_t i = 0; i < sizeof anchos / sizeof anchos[0]; i++) {
        lienzo_borrar(l);
        pintor_grosor(p, anchos[i]);
        pintor_trazar(p, r);
        double suma = suma_alfa_f32(l);
        double esperado = largo * anchos[i];
        comprueba_formato(lienzo_f32_sano(l), "trazo fino %g: sin NaN ni valores raros",
                          anchos[i]);
        comprueba_formato(suma <= esperado * 1.5 + 0.5, "trazo fino %g: alfa total %g, tope %g",
                          anchos[i], suma, esperado * 1.5 + 0.5);
        if (exige_area[i])
            comprueba_formato(suma >= esperado * 0.5,
                              "trazo fino %g: alfa total %g, mínimo %g", anchos[i], suma,
                              esperado * 0.5);
    }

    // El periodo proyectado decide entre guion normal y microscópico.
    const struct {
        double patron[2];
        double duty;
    } guiones[] = {
        {{0.02, 0.02}, 0.5},  // periodo 0,04 px: microscópico
        {{0.3, 0.3}, 0.5},    // periodo 0,6 px: guion normal
        {{0.05, 0.45}, 0.1},  // periodo 0,5 px: guion normal de trazos cortos
    };
    pintor_grosor(p, 1);
    for (size_t i = 0; i < sizeof guiones / sizeof guiones[0]; i++) {
        lienzo_borrar(l);
        pintor_guion(p, guiones[i].patron, 2, 0);
        pintor_trazar(p, r);
        double suma = suma_alfa_f32(l);
        double esperado = largo * guiones[i].duty;
        comprueba_formato(lienzo_f32_sano(l), "guion %zu: sin NaN ni valores raros", i);
        comprueba_formato(suma <= esperado * 2.0 + 2.0, "guion %zu: alfa total %g, tope %g", i,
                          suma, esperado * 2.0 + 2.0);
        comprueba_formato(suma > 0, "guion %zu: dibuja algo (alfa %g)", i, suma);
    }
    pintor_sin_guion(p);

    // El caso microscópico también en U8.
    Lienzo *u = lienzo_nuevo(ancho, alto);
    Pintor *pu = pintor_nuevo(u);
    pintor_guion(pu, guiones[0].patron, 2, 0);
    pintor_trazar(pu, r);
    long suma_u = suma_alfa_u8(u);
    long esperado_u = (long)(largo * 255.0 * guiones[0].duty);
    comprueba_formato(suma_u <= esperado_u * 3 / 2 + 255,
                      "guion microscópico U8: alfa total %ld, tope %ld", suma_u,
                      esperado_u * 3 / 2 + 255);
    comprueba(suma_u > 0, "guion microscópico U8: dibuja algo");

    pintor_libre(pu);
    lienzo_libre(u);
    ruta_libre(r);
    pintor_libre(p);
    lienzo_libre(l);
}

// ----------------------------------------------------------------- bandas

static void configura_pintor(Pintor *p, int trazo, double grosor) {
    pintor_color_relleno(p, (Color){0.2f, 0.6f, 0.3f, 1.0f});
    pintor_color_trazo(p, (Color){0.1f, 0.2f, 0.9f, 1.0f});
    if (trazo) {
        pintor_grosor(p, grosor);
        pintor_union(p, UNION_REDONDA);
        pintor_extremo(p, EXTREMO_REDONDO);
    }
}

static void dibuja_rango(Pintor *p, const Ruta *r, int trazo, ReglaRelleno regla, int y0,
                         int y1) {
    if (trazo) pintor_trazar_rango(p, r, y0, y1);
    else pintor_rellenar_rango(p, r, regla, y0, y1);
}

// 50 escenas aleatorias (relleno o trazo, una o varias subrutas, coordenadas
// que salen del lienzo): la suma de bandas de 1, 2, 8 y 17 filas debe ser
// idéntica byte a byte al rango completo.
static void prueba_bandas_azar(void) {
    uint32_t semilla = 0x7e4d2u;
    const int tamanos[4] = {1, 2, 8, 17};
    for (int caso = 0; caso < 50; caso++) {
        int ancho = 16 + (int)(azar(&semilla) % 17);
        int alto = 16 + (int)(azar(&semilla) % 17);
        Ruta *r = ruta_nueva();
        int nsub = 1 + (int)(azar(&semilla) % 3);
        for (int k = 0; k < nsub; k++) {
            int n = 3 + (int)(azar(&semilla) % 6);
            ruta_mover(r, azar_rango(&semilla, -8, ancho + 8),
                       azar_rango(&semilla, -8, alto + 8));
            for (int i = 1; i < n; i++)
                ruta_linea(r, azar_rango(&semilla, -8, ancho + 8),
                           azar_rango(&semilla, -8, alto + 8));
            ruta_cerrar(r);
        }
        int trazo = (int)(azar(&semilla) & 1);
        double grosor = azar_rango(&semilla, 0.3, 6.0);
        ReglaRelleno regla = (azar(&semilla) & 1) ? REGLA_PAR_IMPAR : REGLA_NO_NULA;

        Lienzo *completo = lienzo_nuevo(ancho, alto);
        Pintor *pc = pintor_nuevo(completo);
        configura_pintor(pc, trazo, grosor);
        dibuja_rango(pc, r, trazo, regla, 0, alto);

        for (int t = 0; t < 4; t++) {
            int tamano = tamanos[t];
            Lienzo *bandas = lienzo_nuevo(ancho, alto);
            Pintor *pb = pintor_nuevo(bandas);
            configura_pintor(pb, trazo, grosor);
            for (int y = 0; y < alto; y += tamano) {
                int y1 = y + tamano < alto ? y + tamano : alto;
                dibuja_rango(pb, r, trazo, regla, y, y1);
            }
            comprueba_formato(lienzos_iguales(completo, bandas),
                              "bandas: caso %d, %s, bandas de %d filas", caso,
                              trazo ? "trazo" : "relleno", tamano);
            pintor_libre(pb);
            lienzo_libre(bandas);
        }
        pintor_libre(pc);
        lienzo_libre(completo);
        ruta_libre(r);
    }
}

// ------------------------------------------------------------ degenerados

// Matrices de determinante 0 (o negativo), anchos negativos, cero, enormes,
// NaN e infinito, y rangos de filas vacíos o fuera del lienzo: nada debe caer
// ni dejar valores raros en el lienzo.
static void prueba_degenerados(void) {
    Lienzo *l = lienzo_nuevo_float(32, 32);
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();
    ruta_rect(r, 4, 4, 12, 12);

    const Matriz matrices[] = {
        {0, 0, 0, 0, 0, 0},    // todo colapsa al origen
        {1, 0, 0, 0, 0, 0},    // determinante 0: se aplana a una línea
        {0, 0, 0, 1, 0, 0},    // determinante 0 al otro eje
        {1, 2, 2, 4, 0, 0},    // determinante 0 con coordenadas mayores
        {-1, 0, 0, 1, 32, 0},  // reflexión: determinante negativo
        {0.5, 0, 0, 0.5, 8, 8},
    };
    for (size_t i = 0; i < sizeof matrices / sizeof matrices[0]; i++) {
        pintor_matriz(p, matrices[i]);
        pintor_rellenar(p, r, REGLA_NO_NULA);
        pintor_rellenar(p, r, REGLA_PAR_IMPAR);
        pintor_trazar(p, r);
        comprueba_formato(lienzo_f32_sano(l), "matriz %zu: el lienzo queda sano", i);
    }

    pintor_matriz(p, matriz_identidad());
    const double anchos[] = {-5.0, 0.0, 1e-9, 1e9, NAN, INFINITY};
    for (size_t i = 0; i < sizeof anchos / sizeof anchos[0]; i++) {
        pintor_grosor(p, anchos[i]);
        pintor_trazar(p, r);
        comprueba_formato(lienzo_f32_sano(l), "grosor %zu (%g): el lienzo queda sano", i,
                          anchos[i]);
    }

    pintor_grosor(p, 2);
    const int rangos[][2] = {{10, 5}, {-1000, -900}, {100, 200}, {-1000000, 1000000}, {0, 0}};
    for (size_t i = 0; i < sizeof rangos / sizeof rangos[0]; i++) {
        pintor_rellenar_rango(p, r, REGLA_NO_NULA, rangos[i][0], rangos[i][1]);
        pintor_trazar_rango(p, r, rangos[i][0], rangos[i][1]);
    }
    // Los extremos de int: el recorte no debe desbordar.
    pintor_rellenar_rango(p, r, REGLA_NO_NULA, INT_MIN, INT_MAX);
    pintor_trazar_rango(p, r, INT_MIN, INT_MAX);
    pintor_rellenar_rango(p, r, REGLA_NO_NULA, INT_MAX, INT_MIN);

    // Después de todo esto, un dibujo normal sigue funcionando.
    lienzo_borrar(l);
    Ruta *q = ruta_nueva();
    ruta_rect(q, 8, 8, 4, 4);
    pintor_grosor(p, 1);
    pintor_rellenar(p, q, REGLA_NO_NULA);
    comprueba_formato(fabsf(pixel_float(l, 9, 9)[3] - 1.0f) < 1e-4f,
                      "tras los degenerados, el dibujo normal sigue bien (alfa %g)",
                      (double)pixel_float(l, 9, 9)[3]);

    ruta_libre(q);
    ruta_libre(r);
    pintor_libre(p);
    lienzo_libre(l);
}

// ----------------------------------------------------------- paso con hueco

// Con paso de fila mayor que el ancho, el relleno escribe solo los píxeles
// visibles y no toca el hueco de relleno.
static void prueba_paso_con_hueco(void) {
    const int ancho = 9, alto = 5;
    const int paso = ancho * 4 + 11;
    Lienzo *l = lienzo_nuevo_paso(ancho, alto, paso);
    comprueba(l != NULL, "paso: el lienzo con hueco se crea");
    if (!l) return;
    comprueba(lienzo_paso(l) == paso, "paso: se conserva el paso pedido");
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();

    // Rectángulo que desborda por los cuatro lados: el atajo de rectángulos
    // alineados lo recorta al lienzo.
    ruta_rect(r, -2, -2, 13, 9);
    pintor_rellenar(p, r, REGLA_NO_NULA);

    int hueco = 1, visible = 1;
    for (int y = 0; y < alto; y++) {
        for (int k = ancho * 4; k < paso; k++)
            if (lienzo_datos_const(l)[(size_t)y * (size_t)paso + (size_t)k] != 0) hueco = 0;
        for (int x = 0; x < ancho; x++)
            if (pixel(l, x, y)[3] != 255) visible = 0;
    }
    comprueba(hueco, "paso: el relleno no toca el hueco de la fila");
    comprueba(visible, "paso: la zona visible queda llena");

    // Triángulo que cubre todo el lienzo por el camino general.
    lienzo_borrar(l);
    ruta_reiniciar(r);
    ruta_mover(r, -20, -20);
    ruta_linea(r, 200, -20);
    ruta_linea(r, -20, 200);
    ruta_cerrar(r);
    pintor_rellenar(p, r, REGLA_NO_NULA);
    hueco = 1;
    visible = 1;
    for (int y = 0; y < alto; y++) {
        for (int k = ancho * 4; k < paso; k++)
            if (lienzo_datos_const(l)[(size_t)y * (size_t)paso + (size_t)k] != 0) hueco = 0;
        for (int x = 0; x < ancho; x++)
            if (pixel(l, x, y)[3] != 255) visible = 0;
    }
    comprueba(hueco, "paso: el camino general tampoco toca el hueco");
    comprueba(visible, "paso: el camino general cubre lo visible");

    // Lo mismo en F32: el hueco son bytes que quedan a cero.
    const int paso_f = ancho * 16 + 24;
    Lienzo *f = lienzo_nuevo_float_paso(ancho, alto, paso_f);
    comprueba(f != NULL && lienzo_paso(f) == paso_f, "paso float: se conserva el paso");
    if (f) {
        Pintor *pf = pintor_nuevo(f);
        ruta_reiniciar(r);
        ruta_rect(r, -2, -2, 13, 9);
        pintor_rellenar(pf, r, REGLA_NO_NULA);
        int hueco_f = 1;
        for (int y = 0; y < alto; y++)
            for (int k = ancho * 16; k < paso_f; k++)
                if (lienzo_datos_const(f)[(size_t)y * (size_t)paso_f + (size_t)k] != 0)
                    hueco_f = 0;
        comprueba(hueco_f, "paso float: el relleno no toca el hueco");
        pintor_libre(pf);
        lienzo_libre(f);
    }
    ruta_libre(r);
    pintor_libre(p);
    lienzo_libre(l);
}

// ------------------------------------------------------------------ main

int main(void) {
    double t0 = ahora();
    prueba_camino_enorme();
    prueba_muchos_subcaminos();
    prueba_fuzz_poligonos();
    prueba_trazos_finisimos();
    prueba_bandas_azar();
    prueba_degenerados();
    prueba_paso_con_hueco();
    double dt = ahora() - t0;
    if (fallos == 0) {
        printf("raster estrés: %d comprobaciones en %.1f s, todo correcto\n", comprobaciones,
               dt);
        return 0;
    }
    printf("raster estrés: %d fallo(s) en %d comprobaciones\n", fallos, comprobaciones);
    return 1;
}
