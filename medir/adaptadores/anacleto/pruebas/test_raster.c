// Pruebas de raster.c: lienzos U8 y F32, rellenos con las dos reglas, trazos
// con uniones y extremos, guiones con fase, recorte acumulado, en pila y por
// camino, matrices de escala y giro, opacidad, color y bandas de filas.
//
// Sin frameworks: main devuelve 0 si todo pasa. Los valores que se pueden
// calcular a mano (rectángulos, recortes, transformaciones enteras) se piden
// exactos; donde decide el suavizado se comprueban propiedades: área cubierta,
// simetría y suma de alfa.
#include "raster.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ANACLETO_PRUEBAS
// Contadores internos de raster.c (solo existen en modo prueba) para
// comprobar que el aplanado se comparte entre bandas.
extern long raster_pruebas_aplanados(void);
extern void raster_pruebas_reiniciar(void);
extern void raster_pruebas_pedir_fila(int fila);
extern int raster_pruebas_cruces(double *xa, double *xb, int *ya, int *yb, int *dir, int max);
#endif

static int fallos;
static int comprobaciones;

static void comprueba(int condicion, const char *que) {
    comprobaciones++;
    if (!condicion) {
        fallos++;
        printf("FALLO: %s\n", que);
    }
}

// Píxel de un lienzo U8 (RGBA premultiplicado, 4 bytes).
static const uint8_t *pixel(const Lienzo *l, int x, int y) {
    return lienzo_datos_const(l) + (size_t)y * (size_t)lienzo_paso(l) + (size_t)x * 4;
}

// Píxel de un lienzo F32 (4 floats).
static const float *pixel_float(const Lienzo *l, int x, int y) {
    return (const float *)lienzo_datos_const(l) + (size_t)y * (size_t)(lienzo_paso(l) / 4) +
           (size_t)x * 4;
}

static void espera_alfa(const Lienzo *l, int x, int y, int esperado, int tolerancia,
                       const char *que) {
    int v = pixel(l, x, y)[3];
    comprobaciones++;
    if (abs(v - esperado) > tolerancia) {
        fallos++;
        printf("FALLO: %s: alfa(%d,%d) = %d, esperado %d ±%d\n", que, x, y, v, esperado,
               tolerancia);
    }
}

static void espera_pixel(const Lienzo *l, int x, int y, int rr, int gg, int bb, int aa,
                        int tolerancia, const char *que) {
    const uint8_t *q = pixel(l, x, y);
    comprobaciones++;
    if (abs(q[0] - rr) > tolerancia || abs(q[1] - gg) > tolerancia ||
        abs(q[2] - bb) > tolerancia || abs(q[3] - aa) > tolerancia) {
        fallos++;
        printf("FALLO: %s: (%d,%d) = %d,%d,%d,%d; esperado %d,%d,%d,%d ±%d\n", que, x, y, q[0],
               q[1], q[2], q[3], rr, gg, bb, aa, tolerancia);
    }
}

static void espera_float(float valor, float esperado, float tolerancia, const char *que) {
    comprobaciones++;
    if (fabsf(valor - esperado) > tolerancia) {
        fallos++;
        printf("FALLO: %s: %g, esperado %g ±%g\n", que, (double)valor, (double)esperado,
               (double)tolerancia);
    }
}

static long suma_alfa(const Lienzo *l) {
    long suma = 0;
    for (int y = 0; y < lienzo_alto(l); y++)
        for (int x = 0; x < lienzo_ancho(l); x++) suma += pixel(l, x, y)[3];
    return suma;
}

// La mezcla fuente-sobre en 8 bits: div255(src*a + dst*(255-a)). Es el oráculo
// contra el que se comprueba el atajo de la ruta opaca.
static int mezcla255(int src, int dst, int a) {
    int x = src * a + dst * (255 - a);
    return (x + 1 + (x >> 8)) >> 8;
}

// Dos lienzos con las mismas dimensiones, paso y contenido byte a byte.
static int lienzos_iguales(const Lienzo *a, const Lienzo *b) {
    if (lienzo_ancho(a) != lienzo_ancho(b) || lienzo_alto(a) != lienzo_alto(b) ||
        lienzo_formato(a) != lienzo_formato(b) || lienzo_paso(a) != lienzo_paso(b))
        return 0;
    size_t bytes = (size_t)lienzo_paso(a) * (size_t)lienzo_alto(a);
    return memcmp(lienzo_datos_const(a), lienzo_datos_const(b), bytes) == 0;
}

// ------------------------------------------------------------------ escenas

typedef struct {
    Lienzo *l;
    Pintor *p;
    Ruta *r;
} Escena;

static Escena escena_u8(int ancho, int alto) {
    Escena e;
    e.l = lienzo_nuevo(ancho, alto);
    e.p = pintor_nuevo(e.l);
    e.r = ruta_nueva();
    return e;
}

static Escena escena_f32(int ancho, int alto) {
    Escena e;
    e.l = lienzo_nuevo_float(ancho, alto);
    e.p = pintor_nuevo(e.l);
    e.r = ruta_nueva();
    return e;
}

static void escena_libre(Escena e) {
    ruta_libre(e.r);
    pintor_libre(e.p);
    lienzo_libre(e.l);
}

// ------------------------------------------------------------------ rutas

// Triángulo rectángulo (0,0)-(4,0)-(0,4): la hipotenusa corta cada fila
// dejando medio píxel en la columna de la diagonal.
static void ruta_triangulo(Ruta *r) {
    ruta_mover(r, 0, 0);
    ruta_linea(r, 4, 0);
    ruta_linea(r, 0, 4);
    ruta_cerrar(r);
}

// Círculo con las cuatro curvas Bézier cúbicas habituales (k = 0.5522847...).
static void ruta_circulo(Ruta *r, double cx, double cy, double radio) {
    const double k = 0.5522847498307936 * radio;
    ruta_mover(r, cx + radio, cy);
    ruta_curva(r, cx + radio, cy + k, cx + k, cy + radio, cx, cy + radio);
    ruta_curva(r, cx - k, cy + radio, cx - radio, cy + k, cx - radio, cy);
    ruta_curva(r, cx - radio, cy - k, cx - k, cy - radio, cx, cy - radio);
    ruta_curva(r, cx + k, cy - radio, cx + radio, cy - k, cx + radio, cy);
    ruta_cerrar(r);
}

// ------------------------------------------------------------------ nulos

static void prueba_nulos(void) {
    comprueba(lienzo_nuevo(0, 4) == NULL, "lienzo: ancho 0 no crea nada");
    comprueba(lienzo_nuevo(4, 0) == NULL, "lienzo: alto 0 no crea nada");
    comprueba(pintor_nuevo(NULL) == NULL, "pintor: sin lienzo no se crea");
    Ruta *r = ruta_nueva();
    comprueba(r != NULL, "ruta: se crea vacía");
    ruta_libre(r);
    ruta_libre(NULL);
    lienzo_libre(NULL);

    Lienzo *l = lienzo_nuevo(1, 1);
    Pintor *p = pintor_nuevo(l);
    pintor_trazar(p, NULL);
    pintor_rellenar(p, NULL, REGLA_NO_NULA);
    espera_alfa(l, 0, 0, 0, 0, "nulos: dibujar sin ruta no toca el lienzo");
    pintor_libre(p);
    lienzo_libre(l);
}

// ------------------------------------------------------------------ relleno

// Rectángulo entero: el atajo de rectángulos alineados cubre justo sus píxeles.
static void prueba_rect_exacto(void) {
    Escena e = escena_u8(16, 16);
    comprueba(lienzo_ancho(e.l) == 16 && lienzo_alto(e.l) == 16 && lienzo_paso(e.l) == 64,
              "rect: dimensiones y paso por defecto");
    comprueba(lienzo_formato(e.l) == LIENZO_U8, "rect: formato U8");
    comprueba(lienzo_datos(e.l) == lienzo_datos_const(e.l), "rect: los dos accesos coinciden");
    ruta_rect(e.r, 2, 3, 5, 4);
    Rect caja = ruta_caja(e.r);
    comprueba(caja.x0 == 2 && caja.y0 == 3 && caja.x1 == 7 && caja.y1 == 7,
              "rect: la caja de la ruta es 2,3-7,7");
    comprueba(!ruta_rota(e.r), "rect: la ruta no está rota");
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 2, 3, 255, 0, "rect: esquina superior izquierda");
    espera_alfa(e.l, 6, 6, 255, 0, "rect: esquina inferior derecha");
    espera_alfa(e.l, 1, 3, 0, 0, "rect: columna anterior");
    espera_alfa(e.l, 7, 3, 0, 0, "rect: columna siguiente");
    espera_alfa(e.l, 2, 2, 0, 0, "rect: fila anterior");
    espera_alfa(e.l, 2, 7, 0, 0, "rect: fila siguiente");
    comprueba(suma_alfa(e.l) == 20 * 255, "rect: 5x4 píxeles a 255");
    escena_libre(e);
}

// Borde parcial: x de 2.5 a 7.5 deja medio píxel en las columnas 2 y 7.
static void prueba_rect_parcial(void) {
    Escena e = escena_u8(16, 16);
    ruta_rect(e.r, 2.5, 3, 5, 4);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 2, 3, 128, 0, "parcial: borde izquierdo a media cobertura");
    espera_alfa(e.l, 3, 3, 255, 0, "parcial: interior pleno");
    espera_alfa(e.l, 6, 6, 255, 0, "parcial: interior abajo a la derecha");
    espera_alfa(e.l, 7, 3, 128, 0, "parcial: borde derecho a media cobertura");
    espera_alfa(e.l, 8, 3, 0, 0, "parcial: fuera por la derecha");
    // 4 filas de 128 + 4*255 + 128 = 5104; el área real es 20 píxeles.
    long suma = suma_alfa(e.l);
    comprueba(suma >= 20 * 255 - 8 && suma <= 20 * 255 + 8,
              "parcial: la suma de alfa da el área");
    escena_libre(e);
}

// Un camino que parece un rectángulo pero repite una esquina no lo es: antes el
// atajo lo pintaba como el cuadrado entero.
static void prueba_rect_degenerado(void) {
    Escena e = escena_u8(16, 16);
    ruta_mover(e.r, 0, 0);
    ruta_linea(e.r, 10, 0);
    ruta_linea(e.r, 10, 10);
    ruta_linea(e.r, 10, 0);
    ruta_cerrar(e.r);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 0,
              "rect degenerado: una esquina repetida no se pinta como el cuadrado");
    escena_libre(e);
}

static void prueba_recorte(void) {
    Escena e = escena_u8(16, 16);
    ruta_rect(e.r, 0, 0, 16, 16);
    pintor_clip_rect(e.p, (Rect){4, 4, 12, 12});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 3, 4, 0, 0, "recorte: fuera por la izquierda");
    espera_alfa(e.l, 4, 4, 255, 0, "recorte: esquina interior");
    espera_alfa(e.l, 11, 11, 255, 0, "recorte: esquina opuesta");
    espera_alfa(e.l, 12, 11, 0, 0, "recorte: fuera por la derecha");
    espera_alfa(e.l, 4, 12, 0, 0, "recorte: fuera por abajo");
    comprueba(suma_alfa(e.l) == 64 * 255, "recorte: quedan 8x8 píxeles");

    // Acumulado: la segunda zona se interseca con la primera.
    lienzo_borrar(e.l);
    pintor_clip_rect(e.p, (Rect){8, 8, 16, 16});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 16 * 255, "recorte acumulado: intersección 4x4");
    espera_alfa(e.l, 7, 8, 0, 0, "recorte acumulado: fuera por la izquierda");
    espera_alfa(e.l, 8, 8, 255, 0, "recorte acumulado: dentro");
    espera_alfa(e.l, 11, 11, 255, 0, "recorte acumulado: dentro abajo");
    espera_alfa(e.l, 12, 12, 0, 0, "recorte acumulado: fuera por abajo");

    // Reinicio: se vuelve a dibujar todo el lienzo.
    lienzo_borrar(e.l);
    pintor_clip_reiniciar(e.p);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 256 * 255, "recorte reiniciado: se dibuja todo");

    // Una zona fuera del lienzo no dibuja nada.
    lienzo_borrar(e.l);
    pintor_clip_rect(e.p, (Rect){20, 20, 30, 30});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 0, "recorte: una zona fuera del lienzo no dibuja nada");
    escena_libre(e);
}

static void prueba_pila_recorte(void) {
    Escena e = escena_u8(16, 16);
    ruta_rect(e.r, 0, 0, 16, 16);
    pintor_clip_rect(e.p, (Rect){2, 2, 14, 14});
    pintor_clip_guardar(e.p);
    pintor_clip_rect(e.p, (Rect){6, 6, 10, 10});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 16 * 255, "pila: manda el recorte más reciente");

    pintor_clip_restaurar(e.p);
    lienzo_borrar(e.l);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 144 * 255, "pila: al restaurar vuelve el recorte anterior");

    // Restaurar de más no cambia nada.
    pintor_clip_restaurar(e.p);
    lienzo_borrar(e.l);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 144 * 255, "pila: restaurar de más no cambia el recorte");
    escena_libre(e);
}

static void prueba_mascara_recorte(void) {
    Escena e = escena_u8(4, 2);
    ruta_rect(e.r, 0, 0, 4, 2);
    static const uint8_t mascara[8] = {255, 128, 0, 64, 0, 255, 64, 128};
    pintor_clip_mascara(e.p, mascara, 4);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 0, 0, 255, 0, "máscara: 255 deja pasar todo");
    espera_alfa(e.l, 1, 0, 128, 0, "máscara: 128 deja medio");
    espera_alfa(e.l, 2, 0, 0, 0, "máscara: 0 tapa");
    espera_alfa(e.l, 3, 0, 64, 0, "máscara: 64 deja un cuarto");
    espera_alfa(e.l, 0, 1, 0, 0, "máscara: segunda fila, 0");
    espera_alfa(e.l, 1, 1, 255, 0, "máscara: segunda fila, 255");
    espera_alfa(e.l, 2, 1, 64, 0, "máscara: segunda fila, 64");

    pintor_clip_mascara(e.p, NULL, 0);
    lienzo_borrar(e.l);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 8 * 255, "máscara: al quitarla se dibuja todo");
    escena_libre(e);
}

// La máscara multiplica cada canal con la división exacta por 255: el valor
// esperado se calcula a mano (src*mascara/255, redondeado hacia abajo).
static void prueba_mascara_exacta(void) {
    Escena e = escena_u8(4, 1);
    ruta_rect(e.r, 0, 0, 4, 1);
    static const uint8_t mascara[4] = {255, 128, 64, 0};
    pintor_clip_mascara(e.p, mascara, 4);
    // 0.5, 0.25 y 0.75 en 8 bits son 128, 64 y 191; el alfa del color es 255.
    pintor_color_relleno(e.p, (Color){0.5f, 0.25f, 0.75f, 1});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_pixel(e.l, 0, 0, 128, 64, 191, 255, 0, "máscara exacta: 255 no cambia");
    espera_pixel(e.l, 1, 0, 64, 32, 95, 128, 0, "máscara exacta: 128");
    espera_pixel(e.l, 2, 0, 32, 16, 47, 64, 0, "máscara exacta: 64");
    espera_pixel(e.l, 3, 0, 0, 0, 0, 0, 0, "máscara exacta: 0 tapa");
    escena_libre(e);
}

// Recorte por camino: un círculo deja fuera las esquinas y recorta el borde;
// un segundo recorte se interseca con el primero y reiniciar lo quita todo.
static void prueba_clip_ruta(void) {
    Escena e = escena_u8(20, 20);
    ruta_circulo(e.r, 10, 10, 6);
    comprueba(pintor_clip_ruta(e.p, e.r, REGLA_NO_NULA) == 1, "recorte por camino: se instala");
    comprueba(pintor_clip_ruta(e.p, NULL, REGLA_NO_NULA) == 0,
              "recorte por camino: sin ruta no se instala y no cambia el anterior");
    ruta_reiniciar(e.r);
    ruta_rect(e.r, 0, 0, 20, 20);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 0, 0, 0, 0, "recorte por camino: esquina fuera");
    espera_alfa(e.l, 19, 0, 0, 0, "recorte por camino: esquina opuesta fuera");
    espera_alfa(e.l, 0, 19, 0, 0, "recorte por camino: esquina abajo fuera");
    espera_alfa(e.l, 19, 19, 0, 0, "recorte por camino: ni la esquina del círculo");
    espera_alfa(e.l, 10, 10, 255, 0, "recorte por camino: el centro pasa entero");
    espera_alfa(e.l, 2, 10, 0, 0, "recorte por camino: fuera por la izquierda");
    espera_alfa(e.l, 17, 10, 0, 0, "recorte por camino: fuera por la derecha");
    const double pi = 3.14159265358979323846;
    long ideal = (long)(pi * 36 * 255);
    comprueba(labs(suma_alfa(e.l) - ideal) <= 260, "recorte por camino: el área es pi*r^2");

    // Segundo recorte por camino: se interseca con el círculo (mitad izquierda).
    lienzo_borrar(e.l);
    ruta_reiniciar(e.r);
    ruta_rect(e.r, 0, 0, 10, 20);
    comprueba(pintor_clip_ruta(e.p, e.r, REGLA_NO_NULA) == 1,
              "recorte por camino: el segundo también se instala");
    ruta_reiniciar(e.r);
    ruta_rect(e.r, 0, 0, 20, 20);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 5, 10, 255, 0, "recortes intersecados: dentro de los dos");
    espera_alfa(e.l, 10, 10, 0, 0, "recortes intersecados: la columna 10 queda fuera");
    espera_alfa(e.l, 15, 10, 0, 0, "recortes intersecados: en el círculo pero fuera del segundo");
    espera_alfa(e.l, 0, 0, 0, 0, "recortes intersecados: la esquina sigue fuera");

    // Reiniciar quita también la máscara del camino.
    lienzo_borrar(e.l);
    pintor_clip_reiniciar(e.p);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 0, 0, 255, 0, "recorte por camino reiniciado: la esquina vuelve");
    espera_alfa(e.l, 19, 19, 255, 0, "recorte por camino reiniciado: todo el lienzo");
    comprueba(suma_alfa(e.l) == 400 * 255, "recorte por camino reiniciado: se dibuja todo");
    escena_libre(e);
}

// La pila del recorte guarda también la máscara del camino: guardar, estrechar
// con el rectángulo y restaurar devuelve el círculo entero.
static void prueba_clip_ruta_pila(void) {
    Escena e = escena_u8(20, 20);
    ruta_circulo(e.r, 10, 10, 6);
    comprueba(pintor_clip_ruta(e.p, e.r, REGLA_NO_NULA) == 1, "pila por camino: se instala");
    pintor_clip_guardar(e.p);
    pintor_clip_rect(e.p, (Rect){10, 0, 20, 20});
    ruta_reiniciar(e.r);
    ruta_rect(e.r, 0, 0, 20, 20);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 5, 10, 0, 0, "pila por camino: el rectángulo estrecha tras guardar");
    espera_alfa(e.l, 14, 10, 255, 0, "pila por camino: dentro del círculo y del rectángulo");
    espera_alfa(e.l, 19, 0, 0, 0, "pila por camino: fuera del círculo, dentro del rectángulo");

    pintor_clip_restaurar(e.p);
    lienzo_borrar(e.l);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 5, 10, 255, 0, "pila por camino: al restaurar vuelve la máscara guardada");
    espera_alfa(e.l, 14, 10, 255, 0, "pila por camino: el centro derecho sigue dentro");
    espera_alfa(e.l, 19, 0, 0, 0, "pila por camino: la esquina sigue fuera del círculo");
    escena_libre(e);
}

// Triángulo: los píxeles plenos valen 255 y los de la diagonal media cobertura.
static void prueba_triangulo(void) {
    Lienzo *a = lienzo_nuevo(8, 8);
    Lienzo *b = lienzo_nuevo(8, 8);
    Pintor *pa = pintor_nuevo(a);
    Pintor *pb = pintor_nuevo(b);
    Ruta *r = ruta_nueva();
    ruta_triangulo(r);
    pintor_rellenar(pa, r, REGLA_NO_NULA);
    pintor_rellenar(pb, r, REGLA_PAR_IMPAR);

    // Calculado a mano: fila 0 llena 0..2 y medio píxel en 3; fila 1, 0..1 y
    // medio en 2; fila 2, 0 y medio en 1; fila 3, medio en 0.
    espera_alfa(a, 0, 0, 255, 0, "triángulo: fila 0 plena");
    espera_alfa(a, 1, 0, 255, 0, "triángulo: fila 0, columna 1");
    espera_alfa(a, 2, 0, 255, 0, "triángulo: fila 0, columna 2");
    espera_alfa(a, 3, 0, 128, 1, "triángulo: borde diagonal en (3,0)");
    espera_alfa(a, 4, 0, 0, 0, "triángulo: fuera de la fila 0");
    espera_alfa(a, 1, 1, 255, 0, "triángulo: fila 1, columna 1");
    espera_alfa(a, 2, 1, 128, 1, "triángulo: borde diagonal en (2,1)");
    espera_alfa(a, 3, 1, 0, 0, "triángulo: fuera de la fila 1");
    espera_alfa(a, 1, 2, 128, 1, "triángulo: borde diagonal en (1,2)");
    espera_alfa(a, 0, 3, 128, 1, "triángulo: borde diagonal en (0,3)");
    espera_alfa(a, 1, 3, 0, 0, "triángulo: fuera de la fila 3");
    espera_alfa(a, 4, 4, 0, 0, "triángulo: fuera del todo");

    long suma = suma_alfa(a);
    comprueba(suma >= 8 * 255 - 8 && suma <= 8 * 255 + 8,
              "triángulo: la suma de alfa da los 8 píxeles del área");
    comprueba(lienzos_iguales(a, b),
              "triángulo: con un solo devanado, no nula y par-impar coinciden");
    ruta_libre(r);
    pintor_libre(pa);
    pintor_libre(pb);
    lienzo_libre(a);
    lienzo_libre(b);
}

// Dos rectángulos anidados en el mismo sentido: no nula rellena el interior,
// par-impar lo deja como agujero.
static void prueba_reglas_anidadas(void) {
    Lienzo *a = lienzo_nuevo(16, 16);
    Lienzo *b = lienzo_nuevo(16, 16);
    Pintor *pa = pintor_nuevo(a);
    Pintor *pb = pintor_nuevo(b);
    Ruta *r = ruta_nueva();
    ruta_rect(r, 2, 2, 8, 8);
    ruta_rect(r, 4, 4, 4, 4);
    pintor_rellenar(pa, r, REGLA_NO_NULA);
    pintor_rellenar(pb, r, REGLA_PAR_IMPAR);
    espera_alfa(a, 5, 5, 255, 0, "no nula: el interior también se rellena");
    espera_alfa(b, 5, 5, 0, 0, "par-impar: el interior es un agujero");
    espera_alfa(a, 3, 3, 255, 0, "no nula: el borde exterior se rellena");
    espera_alfa(b, 3, 3, 255, 0, "par-impar: el borde exterior se rellena");
    espera_alfa(a, 1, 1, 0, 0, "no nula: fuera no hay nada");
    espera_alfa(b, 1, 1, 0, 0, "par-impar: fuera no hay nada");
    comprueba(suma_alfa(a) == 64 * 255, "no nula: los 8x8 píxeles del cuadrado");
    comprueba(suma_alfa(b) == 48 * 255, "par-impar: el anillo de 8x8 menos 4x4");
    ruta_libre(r);
    pintor_libre(pa);
    pintor_libre(pb);
    lienzo_libre(a);
    lienzo_libre(b);
}

// Dos regiones solapadas de signo opuesto: el devanado positivo y el negativo
// se guardan por separado y se combinan, no se restan a secas. En la columna 6
// cada uno cubre 0,4 del píxel: antes se anulaban y ahora queda tono.
static void prueba_devanados_opuestos(void) {
    for (int regla = 0; regla < 2; regla++) {
        Escena e = escena_u8(24, 24);
        // Cuadrado positivo: x 2..6.6, y 2..12.
        ruta_rect(e.r, 2, 2, 4.6, 10);
        // Cuadrado negativo (sentido contrario): x 6.4..16, y 5..15.
        ruta_mover(e.r, 6.4, 5);
        ruta_linea(e.r, 6.4, 15);
        ruta_linea(e.r, 16, 15);
        ruta_linea(e.r, 16, 5);
        ruta_cerrar(e.r);
        pintor_rellenar(e.p, e.r, regla ? REGLA_PAR_IMPAR : REGLA_NO_NULA);
        espera_alfa(e.l, 4, 6, 255, 0, "devanados: solo el positivo");
        espera_alfa(e.l, 10, 6, 255, 0, "devanados: solo el negativo");
        int mezcla = pixel(e.l, 6, 6)[3];
        comprueba(mezcla > 0 && mezcla < 255,
                  "devanados: el píxel con las dos orillas no se anula");
        escena_libre(e);
    }
}

// Diez mil rectángulos alineados en un solo camino, solapados y con los dos
// sentidos (como un nivel del quadtree del abismo): el atajo por tabla de
// devanados tiene que coincidir byte a byte con el camino general, con las dos
// reglas. La máscara toda a 255 no cambia la cobertura, pero desactiva el atajo
// y deja medir el camino general.
static void prueba_rects_alineados(void) {
    enum { N = 10000, ANCHO = 64, ALTO = 64 };
    uint8_t mascara[ANCHO * ALTO];
    memset(mascara, 255, sizeof mascara);
    for (int regla = 0; regla < 2; regla++) {
        ReglaRelleno rr = regla ? REGLA_PAR_IMPAR : REGLA_NO_NULA;
        Ruta *r = ruta_nueva();
        uint32_t s = 2463534242u;
        for (int i = 0; i < N; i++) {
            // xorshift32: secuencia fija y reproducible.
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            int x = (int)(s % 60);
            int y = (int)((s >> 8) % 60);
            int w = 1 + (int)((s >> 16) % 8);
            int h = 1 + (int)((s >> 24) % 8);
            if (i % 3 == 0) {  // sentido contrario al de ruta_rect
                ruta_mover(r, x, y);
                ruta_linea(r, x, y + h);
                ruta_linea(r, x + w, y + h);
                ruta_linea(r, x + w, y);
                ruta_cerrar(r);
            } else {
                ruta_rect(r, x, y, w, h);
            }
        }
        Lienzo *atajo = lienzo_nuevo(ANCHO, ALTO);
        Pintor *pa = pintor_nuevo(atajo);
        pintor_color_relleno(pa, (Color){0.4f, 0.7f, 0.2f, 1});
        pintor_rellenar(pa, r, rr);

        Lienzo *general = lienzo_nuevo(ANCHO, ALTO);
        Pintor *pb = pintor_nuevo(general);
        pintor_color_relleno(pb, (Color){0.4f, 0.7f, 0.2f, 1});
        pintor_clip_mascara(pb, mascara, ANCHO);
        pintor_rellenar(pb, r, rr);

        comprueba(lienzos_iguales(atajo, general),
                  regla ? "rects alineados (par-impar): el atajo coincide con el general"
                        : "rects alineados (no nula): el atajo coincide con el general");
        comprueba(suma_alfa(atajo) > 0, "rects alineados: la escena dibuja algo");
        ruta_libre(r);
        pintor_libre(pa);
        pintor_libre(pb);
        lienzo_libre(atajo);
        lienzo_libre(general);
    }
}

// Círculo por curvas: no hay valores exactos, pero sí simetría y área.
static void prueba_circulo(void) {
    Escena e = escena_u8(20, 20);
    ruta_circulo(e.r, 10, 10, 6);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 10, 10, 255, 0, "círculo: el centro está lleno");
    espera_alfa(e.l, 2, 10, 0, 0, "círculo: fuera por la izquierda");
    espera_alfa(e.l, 17, 10, 0, 0, "círculo: fuera por la derecha");
    espera_alfa(e.l, 10, 2, 0, 0, "círculo: fuera por arriba");
    espera_alfa(e.l, 10, 17, 0, 0, "círculo: fuera por abajo");

    int simetrico = 1;
    for (int y = 0; y < 20; y++)
        for (int x = 0; x < 20; x++) {
            if (abs(pixel(e.l, x, y)[3] - pixel(e.l, 19 - x, y)[3]) > 1) simetrico = 0;
            if (abs(pixel(e.l, x, y)[3] - pixel(e.l, x, 19 - y)[3]) > 1) simetrico = 0;
        }
    comprueba(simetrico, "círculo: simétrico respecto del centro");

    const double pi = 3.14159265358979323846;
    long ideal = (long)(pi * 36 * 255);  // 28840
    long suma = suma_alfa(e.l);
    comprueba(labs(suma - ideal) <= 260, "círculo: el área cubierta es pi*r^2");
    escena_libre(e);
}

// ------------------------------------------------------------------ trazo

// Codo de dos segmentos (10,10)-(30,10)-(30,30) con grosor 8.
static Lienzo *codo(TipoUnion union_, double limite) {
    Lienzo *l = lienzo_nuevo(48, 48);
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();
    pintor_grosor(p, 8);
    pintor_union(p, union_);
    pintor_limite_miter(p, limite);
    ruta_mover(r, 10, 10);
    ruta_linea(r, 30, 10);
    ruta_linea(r, 30, 30);
    pintor_trazar(p, r);
    ruta_libre(r);
    pintor_libre(p);
    return l;
}

static void prueba_uniones(void) {
    Lienzo *miter = codo(UNION_MITER, 10);
    Lienzo *redonda = codo(UNION_REDONDA, 10);
    Lienzo *bisel = codo(UNION_BISEL, 10);
    Lienzo *limitado = codo(UNION_MITER, 1);

    // El segmento horizontal es un rectángulo exacto en los tres.
    espera_alfa(miter, 20, 10, 255, 0, "miter: el segmento se pinta entero");
    espera_alfa(miter, 20, 5, 0, 0, "miter: nada por encima del segmento");
    espera_alfa(miter, 20, 13, 255, 0, "miter: última fila del segmento");
    espera_alfa(miter, 20, 14, 0, 0, "miter: nada por debajo del segmento");

    // La esquina exterior (33,6): solo llega el inglete.
    espera_alfa(miter, 33, 6, 255, 0, "miter: llega a la esquina del inglete");
    espera_alfa(redonda, 33, 6, 0, 0, "redonda: el arco no llega a la esquina");
    espera_alfa(bisel, 33, 6, 0, 0, "bisel: el corte no llega a la esquina");
    espera_alfa(limitado, 33, 6, 0, 0, "miter con límite 1 se convierte en bisel");

    // El centro de la esquina (31,7): inglete y redonda sí, bisel a medias.
    espera_alfa(miter, 31, 7, 255, 0, "miter: rellena el centro de la esquina");
    espera_alfa(redonda, 31, 7, 255, 0, "redonda: rellena el centro de la esquina");
    espera_alfa(bisel, 31, 7, 128, 1, "bisel: deja medio píxel en la diagonal");

    // (32,7): el arco redondo llega (parcialmente: el área exacta del círculo
    // dentro del píxel es ~0,94, y el polígono queda algo más dentro) y el
    // bisel no.
    espera_alfa(redonda, 32, 7, 224, 32, "redonda: cubre (32,7)");
    espera_alfa(bisel, 32, 7, 0, 0, "bisel: no cubre (32,7)");

    lienzo_libre(miter);
    lienzo_libre(redonda);
    lienzo_libre(bisel);
    lienzo_libre(limitado);
}

// Segmento horizontal (10,10)-(30,10) de grosor 8 con un extremo dado.
static Lienzo *segmento(TipoExtremo extremo) {
    Lienzo *l = lienzo_nuevo(48, 32);
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();
    pintor_grosor(p, 8);
    pintor_extremo(p, extremo);
    ruta_mover(r, 10, 10);
    ruta_linea(r, 30, 10);
    pintor_trazar(p, r);
    ruta_libre(r);
    pintor_libre(p);
    return l;
}

static void prueba_extremos(void) {
    Lienzo *recto = segmento(EXTREMO_RECTO);
    Lienzo *cuadrado = segmento(EXTREMO_CUADRADO);
    Lienzo *redondo = segmento(EXTREMO_REDONDO);

    espera_alfa(recto, 29, 10, 255, 0, "recto: el segmento llega al final");
    espera_alfa(recto, 8, 10, 0, 0, "recto: no sobresale por delante");
    espera_alfa(recto, 30, 10, 0, 0, "recto: acaba justo en el extremo");
    espera_alfa(recto, 31, 10, 0, 0, "recto: el otro extremo tampoco sobresale");

    espera_alfa(cuadrado, 8, 10, 255, 0, "cuadrado: sobresale medio grosor");
    espera_alfa(cuadrado, 6, 13, 255, 0, "cuadrado: esquina viva");
    espera_alfa(cuadrado, 5, 10, 0, 0, "cuadrado: no pasa de medio grosor");
    espera_alfa(cuadrado, 31, 10, 255, 0, "cuadrado: el otro extremo también");

    espera_alfa(redondo, 8, 10, 255, 0, "redondo: cubre el centro del casquete");
    espera_alfa(redondo, 6, 13, 0, 0, "redondo: la esquina del cuadrado queda fuera");
    espera_alfa(redondo, 31, 10, 255, 0, "redondo: el otro extremo también");

    lienzo_libre(recto);
    lienzo_libre(cuadrado);
    lienzo_libre(redondo);
}

// ISO 32000-1 §8.5.3.1: un `m S` suelto no pinta nada. Un `m h S` o un
// `m x y l S` de longitud cero sí es un subcamino degenerado (§8.4.3.3).
static void prueba_extremo_punto(void) {
    Escena e = escena_u8(32, 32);
    pintor_grosor(e.p, 8);
    ruta_mover(e.r, 16, 16);
    pintor_extremo(e.p, EXTREMO_RECTO);
    pintor_trazar(e.p, e.r);
    comprueba(suma_alfa(e.l) == 0, "punto: m S con extremo recto no dibuja nada");
    pintor_extremo(e.p, EXTREMO_REDONDO);
    pintor_trazar(e.p, e.r);
    comprueba(suma_alfa(e.l) == 0, "punto: m S con extremo redondo no dibuja nada");
    pintor_extremo(e.p, EXTREMO_CUADRADO);
    pintor_trazar(e.p, e.r);
    comprueba(suma_alfa(e.l) == 0, "punto: m S con extremo cuadrado no pinta nada");

    ruta_reiniciar(e.r);
    ruta_mover(e.r, 16, 16);
    ruta_cerrar(e.r);
    pintor_extremo(e.p, EXTREMO_REDONDO);
    pintor_trazar(e.p, e.r);
    espera_alfa(e.l, 16, 16, 255, 0, "punto: m h S redondo dibuja un disco");
    espera_alfa(e.l, 12, 12, 0, 0, "punto: la esquina del disco de m h queda fuera");
    lienzo_borrar(e.l);
    pintor_extremo(e.p, EXTREMO_RECTO);
    pintor_trazar(e.p, e.r);
    comprueba(suma_alfa(e.l) == 0, "punto: m h S recto no pinta nada");
    lienzo_borrar(e.l);
    pintor_extremo(e.p, EXTREMO_CUADRADO);
    pintor_trazar(e.p, e.r);
    comprueba(suma_alfa(e.l) == 0, "punto: m h S cuadrado no pinta nada (ISO 8.4.3.3)");

    lienzo_borrar(e.l);
    ruta_reiniciar(e.r);
    ruta_mover(e.r, 16, 16);
    ruta_linea(e.r, 16, 16);
    pintor_extremo(e.p, EXTREMO_REDONDO);
    pintor_trazar(e.p, e.r);
    espera_alfa(e.l, 16, 16, 255, 0, "punto: m x y l S redondo dibuja un disco");
    lienzo_borrar(e.l);
    pintor_extremo(e.p, EXTREMO_RECTO);
    pintor_trazar(e.p, e.r);
    comprueba(suma_alfa(e.l) == 0, "punto: m x y l S recto no pinta nada");
    escena_libre(e);
}

// Polígono de área nula: no se rellena la caja que lo encierra.
static void prueba_poligono_plano(void) {
    Escena e = escena_u8(16, 16);
    ruta_mover(e.r, 0, 0);
    ruta_linea(e.r, 16, 0);
    ruta_linea(e.r, 0, 0);
    ruta_linea(e.r, 0, 16);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 0, "polígono plano: no nula no pinta la caja");
    lienzo_borrar(e.l);
    pintor_rellenar(e.p, e.r, REGLA_PAR_IMPAR);
    comprueba(suma_alfa(e.l) == 0, "polígono plano: par-impar no pinta la caja");
    escena_libre(e);
}

// Mil triángulos finos pegados: el atajo de agujas no puede dejar costuras.
static void prueba_triangulos_pegados(void) {
    enum { N = 1000, ANCHO = 128, ALTO = 48 };
    Escena e = escena_u8(ANCHO, ALTO);
    for (int i = 0; i < N; i++) {
        double x = 10.0 + i * 0.1;
        if (i % 2 == 0) {
            ruta_mover(e.r, x - 0.1, 8);
            ruta_linea(e.r, x + 0.1, 8);
            ruta_linea(e.r, x, 40);
        } else {
            ruta_mover(e.r, x - 0.1, 40);
            ruta_linea(e.r, x, 8);
            ruta_linea(e.r, x + 0.1, 40);
        }
        ruta_cerrar(e.r);
    }
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 20, 24, 255, 0, "triángulos pegados: el interior está lleno");
    espera_alfa(e.l, 60, 24, 255, 0, "triángulos pegados: no hay rendija en el centro");
    espera_alfa(e.l, 100, 24, 255, 0, "triángulos pegados: el final de la tira está lleno");
    espera_alfa(e.l, 4, 24, 0, 0, "triángulos pegados: fuera a la izquierda");
    long llenos = 0;
    for (int x = 12; x < 108; x++)
        if (pixel(e.l, x, 24)[3] >= 250) llenos++;
    comprueba(llenos >= 90, "triángulos pegados: la fila media no tiene huecos");
    escena_libre(e);
}

// Rectángulo trazado y cerrado: marco de 24x14 menos el agujero de 16x6.
static void prueba_trazo_cerrado(void) {
    Escena e = escena_u8(40, 30);
    pintor_grosor(e.p, 4);
    pintor_union(e.p, UNION_MITER);
    ruta_rect(e.r, 10, 10, 20, 10);
    pintor_trazar(e.p, e.r);
    espera_alfa(e.l, 9, 9, 255, 0, "trazo cerrado: la esquina se extiende");
    espera_alfa(e.l, 20, 9, 255, 0, "trazo cerrado: el marco superior se pinta");
    espera_alfa(e.l, 20, 11, 255, 0, "trazo cerrado: el marco se pinta");
    espera_alfa(e.l, 20, 13, 0, 0, "trazo cerrado: el agujero central queda vacío");
    comprueba(suma_alfa(e.l) == 240 * 255, "trazo cerrado: el marco mide 24x14 - 16x6");
    escena_libre(e);
}

// El grosor llega en unidades de usuario y la matriz se compone una sola vez:
// con escala 2 y grosor 1 el resultado es el mismo que sin escala y grosor 2.
static void prueba_escala_grosor(void) {
    Ruta *r = ruta_nueva();

    Lienzo *uno = lienzo_nuevo(80, 24);
    Pintor *p1 = pintor_nuevo(uno);
    pintor_grosor(p1, 2);
    ruta_mover(r, 4, 8);
    ruta_linea(r, 64, 8);
    pintor_trazar(p1, r);

    Lienzo *dos = lienzo_nuevo(80, 24);
    Pintor *p2 = pintor_nuevo(dos);
    pintor_matriz(p2, (Matriz){2, 0, 0, 2, 0, 0});
    pintor_grosor(p2, 1);
    ruta_reiniciar(r);
    ruta_mover(r, 2, 4);
    ruta_linea(r, 32, 4);
    pintor_trazar(p2, r);

    Lienzo *medio = lienzo_nuevo(80, 24);
    Pintor *p3 = pintor_nuevo(medio);
    pintor_matriz(p3, (Matriz){0.5, 0, 0, 0.5, 0, 0});
    pintor_grosor(p3, 4);
    ruta_reiniciar(r);
    ruta_mover(r, 8, 16);
    ruta_linea(r, 128, 16);
    pintor_trazar(p3, r);

    comprueba(lienzos_iguales(uno, dos), "escala: grosor 1 con matriz 2 es igual que grosor 2");
    comprueba(lienzos_iguales(uno, medio), "escala: grosor 4 con matriz 0,5 es igual que grosor 2");
    comprueba(suma_alfa(uno) == 60 * 2 * 255, "escala: el segmento mide 60x2");

    ruta_libre(r);
    pintor_libre(p1);
    pintor_libre(p2);
    pintor_libre(p3);
    lienzo_libre(uno);
    lienzo_libre(dos);
    lienzo_libre(medio);
}

// ------------------------------------------------------------------ guiones

static void prueba_guiones(void) {
    const double patron[2] = {10, 10};
    const double impar[1] = {5};
    const double par[2] = {5, 5};
    Escena e = escena_u8(128, 24);
    pintor_grosor(e.p, 2);
    ruta_mover(e.r, 0, 12);
    ruta_linea(e.r, 128, 12);

    pintor_guion(e.p, patron, 2, 0);
    pintor_trazar(e.p, e.r);
    espera_alfa(e.l, 7, 11, 255, 0, "guion: fase 0 enciende 0-10");
    espera_alfa(e.l, 17, 11, 0, 0, "guion: fase 0 apaga 10-20");
    espera_alfa(e.l, 27, 11, 255, 0, "guion: fase 0 vuelve a encender");

    Lienzo *fase5 = lienzo_nuevo(128, 24);
    Pintor *p5 = pintor_nuevo(fase5);
    pintor_grosor(p5, 2);
    pintor_guion(p5, patron, 2, 5);
    pintor_trazar(p5, e.r);
    espera_alfa(fase5, 7, 11, 0, 0, "guion: fase 5 apaga antes");
    espera_alfa(fase5, 17, 11, 255, 0, "guion: fase 5 enciende antes");

    // La fase se repite con el periodo completo (20): 20 == 0 y 22 == 2.
    // (12 no equivale a 2: queda 2 unidades dentro del tramo apagado.)
    Lienzo *fase20 = lienzo_nuevo(128, 24);
    Pintor *p20 = pintor_nuevo(fase20);
    pintor_grosor(p20, 2);
    pintor_guion(p20, patron, 2, 20);
    pintor_trazar(p20, e.r);
    comprueba(lienzos_iguales(e.l, fase20), "guion: fase 20 es la misma que fase 0");

    Lienzo *fase2 = lienzo_nuevo(128, 24);
    Lienzo *fase22 = lienzo_nuevo(128, 24);
    Pintor *p2 = pintor_nuevo(fase2);
    Pintor *p22 = pintor_nuevo(fase22);
    pintor_grosor(p2, 2);
    pintor_grosor(p22, 2);
    pintor_guion(p2, patron, 2, 2);
    pintor_guion(p22, patron, 2, 22);
    pintor_trazar(p2, e.r);
    pintor_trazar(p22, e.r);
    comprueba(lienzos_iguales(fase2, fase22), "guion: fase 22 es la misma que fase 2");

    // Un patrón impar se repite: {5} equivale a {5,5}.
    Lienzo *a = lienzo_nuevo(64, 24);
    Lienzo *b = lienzo_nuevo(64, 24);
    Pintor *pa = pintor_nuevo(a);
    Pintor *pb = pintor_nuevo(b);
    pintor_grosor(pa, 2);
    pintor_grosor(pb, 2);
    pintor_guion(pa, impar, 1, 0);
    pintor_guion(pb, par, 2, 0);
    pintor_trazar(pa, e.r);
    pintor_trazar(pb, e.r);
    espera_alfa(a, 2, 11, 255, 0, "guion impar: enciende 0-5");
    espera_alfa(a, 7, 11, 0, 0, "guion impar: apaga 5-10");
    espera_alfa(a, 12, 11, 255, 0, "guion impar: vuelve a encender");
    comprueba(lienzos_iguales(a, b), "guion impar: {5} equivale a {5,5}");

    // Sin guion vuelve a ser una línea continua.
    pintor_sin_guion(pa);
    lienzo_borrar(a);
    pintor_trazar(pa, e.r);
    espera_alfa(a, 7, 11, 255, 0, "guion: al quitarlo la línea es continua");
    espera_alfa(a, 17, 11, 255, 0, "guion: al quitarlo no hay huecos");

    ruta_libre(e.r);
    pintor_libre(e.p);
    lienzo_libre(e.l);
    pintor_libre(p5);
    lienzo_libre(fase5);
    pintor_libre(p20);
    lienzo_libre(fase20);
    pintor_libre(p2);
    pintor_libre(p22);
    lienzo_libre(fase2);
    lienzo_libre(fase22);
    pintor_libre(pa);
    pintor_libre(pb);
    lienzo_libre(a);
    lienzo_libre(b);
}

// Traza una línea con guion de dos tramos y devuelve el lienzo.
static Lienzo *guion_con(Matriz m, double grosor, const double *patron, double fase, double x0,
                         double y0, double x1, double y1) {
    Lienzo *l = lienzo_nuevo(80, 24);
    if (!l) return NULL;
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();
    pintor_matriz(p, m);
    pintor_grosor(p, grosor);
    pintor_guion(p, patron, 2, fase);
    ruta_mover(r, x0, y0);
    ruta_linea(r, x1, y1);
    pintor_trazar(p, r);
    ruta_libre(r);
    pintor_libre(p);
    return l;
}

// El guion y la fase también llegan en unidades de usuario: la matriz se
// compone una sola vez al copiarlos.
static void prueba_escala_guion(void) {
    const double p44[2] = {4, 4}, p22[2] = {2, 2}, p88[2] = {8, 8};
    Matriz id = matriz_identidad();
    Matriz x2 = {2, 0, 0, 2, 0, 0};
    Matriz x05 = {0.5, 0, 0, 0.5, 0, 0};

    Lienzo *a = guion_con(id, 2, p44, 0, 4, 8, 64, 8);
    Lienzo *b = guion_con(x2, 1, p22, 0, 2, 4, 32, 4);
    Lienzo *c = guion_con(x05, 4, p88, 0, 8, 16, 128, 16);
    comprueba(lienzos_iguales(a, b), "escala: guion {2,2} con matriz 2 es {4,4}");
    comprueba(lienzos_iguales(a, c), "escala: guion {8,8} con matriz 0,5 es {4,4}");

    Lienzo *f1 = guion_con(id, 2, p44, 2, 4, 8, 64, 8);
    Lienzo *f2 = guion_con(x2, 1, p22, 1, 2, 4, 32, 4);
    comprueba(lienzos_iguales(f1, f2), "escala: la fase también se compone una vez");

    lienzo_libre(a);
    lienzo_libre(b);
    lienzo_libre(c);
    lienzo_libre(f1);
    lienzo_libre(f2);
}

// Periodo subpíxel: el trazo se pinta continuo con la opacidad media del
// patrón (primer momento del tramo encendido), así que la suma de alfa es la
// fracción encendida por el área, salvo el redondeo del tono a 8 bits.
static void prueba_guion_subpixel(void) {
    const double patron[2] = {0.01, 0.01};
    Escena e = escena_u8(64, 8);
    pintor_grosor(e.p, 2);
    ruta_mover(e.r, 0, 4);
    ruta_linea(e.r, 64, 4);
    pintor_guion(e.p, patron, 2, 0);
    pintor_trazar(e.p, e.r);
    long area = 64 * 2;  // la línea de grosor 2 cubre dos filas enteras
    long ideal = area * 255 / 2;
    comprueba(labs(suma_alfa(e.l) - ideal) <= area * 3,
              "guion subpíxel: el tono medio es la fracción encendida");
    escena_libre(e);
}

// Fase negativa, guiones de longitud cero y patrón degenerado.
static void prueba_guion_fase_y_nulos(void) {
    const double patron[2] = {10, 10};
    const double nulo[2] = {0, 8};
    Escena e = escena_u8(64, 24);
    pintor_grosor(e.p, 2);
    ruta_mover(e.r, 0, 12);
    ruta_linea(e.r, 64, 12);

    pintor_guion(e.p, patron, 2, -5);
    pintor_trazar(e.p, e.r);
    Lienzo *fase15 = lienzo_nuevo(64, 24);
    Pintor *p15 = pintor_nuevo(fase15);
    pintor_grosor(p15, 2);
    pintor_guion(p15, patron, 2, 15);
    pintor_trazar(p15, e.r);
    comprueba(lienzos_iguales(e.l, fase15), "guion: fase -5 equivale a fase 15");

    lienzo_borrar(e.l);
    pintor_extremo(e.p, EXTREMO_REDONDO);
    pintor_guion(e.p, nulo, 2, 0);
    pintor_trazar(e.p, e.r);
    comprueba(pixel(e.l, 0, 12)[3] > 0, "guion nulo: el remate redondo pinta el punto");
    comprueba(pixel(e.l, 8, 12)[3] > 0, "guion nulo: el siguiente punto también");
    comprueba(pixel(e.l, 4, 12)[3] == 0, "guion nulo: el hueco queda vacío");

    lienzo_borrar(e.l);
    pintor_extremo(e.p, EXTREMO_RECTO);
    pintor_trazar(e.p, e.r);
    comprueba(suma_alfa(e.l) == 0, "guion nulo: el remate plano no pinta nada");

    lienzo_borrar(e.l);
    pintor_extremo(e.p, EXTREMO_CUADRADO);
    pintor_trazar(e.p, e.r);
    comprueba(pixel(e.l, 0, 12)[3] > 0, "guion nulo: el remate cuadrado pinta el cuadrado");

    pintor_libre(p15);
    lienzo_libre(fase15);
    escena_libre(e);
}

// ------------------------------------------------------------------ matrices

static Lienzo *rect_matriz(Matriz m, double x, double y, double ancho, double alto, int ancho_l,
                           int alto_l) {
    Lienzo *l = lienzo_nuevo(ancho_l, alto_l);
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();
    pintor_matriz(p, m);
    ruta_rect(r, x, y, ancho, alto);
    pintor_rellenar(p, r, REGLA_NO_NULA);
    ruta_libre(r);
    pintor_libre(p);
    return l;
}

static void prueba_matrices(void) {
    // Escala 2: (1,2)-(4,4) pasa a (2,4)-(8,8), 6x4 píxeles.
    Lienzo *escala2 = rect_matriz((Matriz){2, 0, 0, 2, 0, 0}, 1, 2, 3, 2, 20, 20);
    espera_alfa(escala2, 2, 4, 255, 0, "escala 2: esquina superior izquierda");
    espera_alfa(escala2, 7, 7, 255, 0, "escala 2: esquina inferior derecha");
    espera_alfa(escala2, 1, 4, 0, 0, "escala 2: antes no hay nada");
    espera_alfa(escala2, 8, 7, 0, 0, "escala 2: después no hay nada");
    comprueba(suma_alfa(escala2) == 24 * 255, "escala 2: 6x4 píxeles");

    // Escala 0.5: (4,4)-(12,8) pasa a (2,2)-(6,4), 4x2 píxeles.
    Lienzo *escala_media = rect_matriz((Matriz){0.5, 0, 0, 0.5, 0, 0}, 4, 4, 8, 4, 20, 20);
    espera_alfa(escala_media, 2, 2, 255, 0, "escala 0.5: esquina");
    espera_alfa(escala_media, 5, 3, 255, 0, "escala 0.5: esquina opuesta");
    espera_alfa(escala_media, 6, 3, 0, 0, "escala 0.5: fuera");
    comprueba(suma_alfa(escala_media) == 8 * 255, "escala 0.5: 4x2 píxeles");

    // Giro de 90°: (x,y) -> (-y+8, x); (2,2)-(8,5) pasa a (3,2)-(6,8), 3x6.
    Lienzo *giro90 = rect_matriz((Matriz){0, 1, -1, 0, 8, 0}, 2, 2, 6, 3, 20, 20);
    espera_alfa(giro90, 3, 2, 255, 0, "giro 90: esquina");
    espera_alfa(giro90, 5, 7, 255, 0, "giro 90: esquina opuesta");
    espera_alfa(giro90, 2, 2, 0, 0, "giro 90: fuera por la izquierda");
    espera_alfa(giro90, 6, 2, 0, 0, "giro 90: fuera por la derecha");
    comprueba(suma_alfa(giro90) == 18 * 255, "giro 90: 3x6 píxeles");

    // Giro de 180°: (x,y) -> (10-x, 10-y); (2,3)-(6,5) pasa a (4,5)-(8,7).
    Lienzo *giro180 = rect_matriz((Matriz){-1, 0, 0, -1, 10, 10}, 2, 3, 4, 2, 20, 20);
    espera_alfa(giro180, 4, 5, 255, 0, "giro 180: esquina");
    espera_alfa(giro180, 7, 6, 255, 0, "giro 180: esquina opuesta");
    comprueba(suma_alfa(giro180) == 8 * 255, "giro 180: 4x2 píxeles");

    // Giro de 45°: sin valores exactos, pero el área se conserva.
    const double c = sqrt(0.5);
    Lienzo *giro45 = rect_matriz((Matriz){c, c, -c, c, 8, 8}, 0, 0, 8, 4, 32, 32);
    long suma = suma_alfa(giro45);
    comprueba(labs(suma - 32 * 255) <= 160, "giro 45: el área se conserva");

    // La matriz actual se lee como se escribió.
    Lienzo *l = lienzo_nuevo(4, 4);
    Pintor *p = pintor_nuevo(l);
    pintor_matriz(p, (Matriz){1, 2, 3, 4, 5, 6});
    Matriz m = pintor_matriz_actual(p);
    comprueba(m.a == 1 && m.b == 2 && m.c == 3 && m.d == 4 && m.e == 5 && m.f == 6,
              "matriz: pintor_matriz_actual devuelve la puesta");
    pintor_libre(p);
    lienzo_libre(l);

    lienzo_libre(escala2);
    lienzo_libre(escala_media);
    lienzo_libre(giro90);
    lienzo_libre(giro180);
    lienzo_libre(giro45);
}

// Coordenadas enormes: el paso a punto fijo se acota antes de redondear (el
// redondeo de un doble fuera de rango sería indefinido) y el triángulo, que
// cubre el lienzo, se pinta entero.
static void prueba_coordenadas_enormes(void) {
    Escena e = escena_u8(8, 8);
    ruta_mover(e.r, -1e15, 0);
    ruta_linea(e.r, 1e15, 0);
    ruta_linea(e.r, 0, 1e15);
    ruta_cerrar(e.r);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 8 * 8 * 255, "enorme: cubre el lienzo sin desbordar");
    escena_libre(e);
}

// Muchos puntos en una sola ruta: más que la capacidad inicial y aún en doble
// (por debajo del umbral de compactación). Cada punto son DOS dobles y la
// reserva tiene que dar los dos; con una reserva corta, ASan lo ve como
// heap-buffer-overflow al escribir la segunda coordenada.
static void prueba_ruta_muchos_puntos(void) {
    Escena e = escena_u8(32, 32);
    for (int vuelta = 0; vuelta < 4; vuelta++) {
        ruta_mover(e.r, 4, 4);
        for (int x = 5; x <= 24; x++) ruta_linea(e.r, x, 4);
        for (int y = 5; y <= 24; y++) ruta_linea(e.r, 24, y);
        for (int x = 23; x >= 4; x--) ruta_linea(e.r, x, 24);
        for (int y = 23; y >= 4; y--) ruta_linea(e.r, 4, y);
        ruta_cerrar(e.r);
    }
    comprueba(!ruta_rota(e.r), "muchos puntos: la ruta de 324 puntos no se trunca");
    Rect caja = ruta_caja(e.r);
    comprueba(caja.x0 == 4 && caja.y0 == 4 && caja.x1 == 24 && caja.y1 == 24,
              "muchos puntos: la caja cubre todos los puntos");
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    long suma = suma_alfa(e.l);
    comprueba(labs(suma - 20 * 20 * 255) <= 400,
              "muchos puntos: el cuadrado de 20x20 se rellena entero");
    escena_libre(e);
}

// Cien subcaminos de tres comandos (mover, linea, cerrar): cap vale a la vez
// para los puntos y para los comandos, y CERRAR añade un comando sin punto.
// Antes la reserva solo contaba puntos y cmd[n++] se salía del bloque (ASan:
// heap-buffer-overflow); ahora la ruta se rellena y se traza entera.
static void prueba_muchos_cerrar(void) {
    Escena e = escena_u8(32, 32);
    for (int i = 0; i < 100; i++) {
        double x = 4.0 + (double)(i % 20);
        double y = 4.0 + (double)(i / 20);
        ruta_mover(e.r, x, y);
        ruta_linea(e.r, x + 4, y + 4);
        ruta_cerrar(e.r);
    }
    comprueba(!ruta_rota(e.r), "cerrar: 300 comandos caben sin desbordar");
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    pintor_trazar(e.p, e.r);
    comprueba(suma_alfa(e.l) > 0, "cerrar: la ruta se rellena y se traza");
    escena_libre(e);
}

// Curva degenerada: cuerda corta y puntos de control enormes pero finitos
// (1e150: con valores mayores los cuadrados desbordan a infinito y la prueba
// de planitud se cumple sola). La relación entre el error y la cuerda no cambia
// al subdividir, así que nunca se considera plana: corta el tope de nivel y, en
// una ruta con muchas, el presupuesto de segmentos. Al cortarse, la ruta de
// destino se marca rota y el dibujo se descarta entero.
static void prueba_curva_degenerada(void) {
    Escena e = escena_u8(32, 32);
    // 400 curvas: con 4096 hojas cada una, muy por encima del presupuesto.
    for (int i = 0; i < 400; i++) {
        double x = 8.0 + (double)(i % 8);
        double y = 8.0 + (double)((i / 8) % 8);
        ruta_mover(e.r, x, y);
        ruta_curva(e.r, x, 1e150, x, -1e150, x + 1, y);
    }
    double t0 = ahora();
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    double dt = ahora() - t0;
    comprueba(dt < 10.0, "curva degenerada: el relleno termina rápido");
    comprueba(suma_alfa(e.l) == 0,
              "curva degenerada: la ruta cortada no se pinta a medias (relleno)");

    lienzo_borrar(e.l);
    pintor_grosor(e.p, 2);
    t0 = ahora();
    pintor_trazar(e.p, e.r);
    dt = ahora() - t0;
    comprueba(dt < 10.0, "curva degenerada: el trazo termina rápido");
    comprueba(suma_alfa(e.l) == 0,
              "curva degenerada: la ruta cortada no se pinta a medias (trazo)");

    // El pintor queda sano: una forma normal se sigue dibujando.
    ruta_reiniciar(e.r);
    ruta_rect(e.r, 4, 4, 8, 8);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 64 * 255, "curva degenerada: después se dibuja con normalidad");
    escena_libre(e);
}

// Un punto de control no finito (una matriz con infinitos aplicada a una
// coordenada 0 da NaN) haría que la prueba de planitud fuese NaN y no se
// cumpliese nunca. Se corta en el acto y se entrega la cuerda al destino
// finito, así que el subcamino no se pierde.
static void prueba_curva_no_finita(void) {
    Escena e = escena_u8(32, 32);
    ruta_mover(e.r, 4, 4);
    ruta_curva(e.r, INFINITY, 4, NAN, 4, 28, 4);
    ruta_linea(e.r, 4, 28);
    ruta_cerrar(e.r);
    double t0 = ahora();
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    double dt = ahora() - t0;
    comprueba(dt < 1.0, "curva no finita: termina en el acto");
    espera_alfa(e.l, 6, 6, 255, 0, "curva no finita: la cuerda al destino finito se pinta");
    espera_alfa(e.l, 26, 26, 0, 0, "curva no finita: fuera del triángulo no hay nada");
    escena_libre(e);
}

// ------------------------------------------------------------------ color

static void prueba_color_y_opacidad(void) {
    Escena e = escena_u8(4, 4);
    ruta_rect(e.r, 0, 0, 4, 4);

    // 0.5, 0.25 y 0.75 en 8 bits son 128, 64 y 191.
    pintor_color_relleno(e.p, (Color){0.5f, 0.25f, 0.75f, 1.0f});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_pixel(e.l, 1, 1, 128, 64, 191, 255, 0, "color: 0.5,0.25,0.75 opaco");

    lienzo_borrar(e.l);
    pintor_color_relleno(e.p, (Color){0, 0, 0, 1});
    pintor_opacidad(e.p, 0.5f);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_pixel(e.l, 1, 1, 0, 0, 0, 128, 0, "opacidad: 0.5 deja alfa 128");

    lienzo_borrar(e.l);
    pintor_opacidad(e.p, 1);
    pintor_color_relleno(e.p, (Color){1, 0, 0, 0.5f});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_pixel(e.l, 1, 1, 255, 0, 0, 128, 0, "color: el alfa del color también cuenta");

    // Segunda pasada: blanco al 50% sobre negro deja gris 128 y alfa 255.
    lienzo_borrar(e.l);
    pintor_color_relleno(e.p, (Color){0, 0, 0, 1});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    pintor_color_relleno(e.p, (Color){1, 1, 1, 1});
    pintor_opacidad(e.p, 0.5f);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_pixel(e.l, 1, 1, 128, 128, 128, 255, 0, "mezcla: blanco al 50% sobre negro");

    // Opacidad 0 no dibuja nada.
    lienzo_borrar(e.l);
    pintor_opacidad(e.p, 0);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 0, "opacidad 0: no se dibuja nada");
    escena_libre(e);
}

// La ruta opaca escribe el color tal cual donde la cobertura es plena, y donde
// es parcial mezcla con la fórmula de siempre.
static void prueba_opaco(void) {
    // Primero el triángulo solo, sobre lienzo transparente: ahí el alfa que
    // queda es exactamente la cobertura de cada píxel.
    Escena c = escena_u8(16, 16);
    ruta_triangulo(c.r);
    pintor_color_relleno(c.p, (Color){1, 0, 0, 1});
    pintor_rellenar(c.p, c.r, REGLA_NO_NULA);
    int aa = pixel(c.l, 3, 0)[3];
    comprueba(aa > 0 && aa < 255, "opaco: la diagonal deja cobertura parcial");

    // Ahora el mismo triángulo rojo opaco sobre un fondo verde opaco.
    Escena e = escena_u8(16, 16);
    ruta_rect(e.r, 0, 0, 16, 16);
    pintor_color_relleno(e.p, (Color){0, 1, 0, 1});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    ruta_reiniciar(e.r);
    ruta_triangulo(e.r);
    pintor_color_relleno(e.p, (Color){1, 0, 0, 1});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_pixel(e.l, 0, 0, 255, 0, 0, 255, 0, "opaco: la cobertura plena tapa el fondo");
    espera_pixel(e.l, 2, 0, 255, 0, 0, 255, 0, "opaco: otra columna plena");
    espera_pixel(e.l, 3, 0, mezcla255(255, 0, aa), mezcla255(0, 255, aa), 0,
                 mezcla255(255, 255, aa), 0, "opaco: la cobertura parcial mezcla");
    escena_libre(c);
    escena_libre(e);
}

// El atajo opaco tiene que dar exactamente lo mismo que la mezcla general. Se
// compara el relleno normal con el mismo relleno pasado por una máscara toda a
// 255: la máscara no cambia la cobertura, pero obliga a multiplicar píxel a
// píxel (y desactiva el atajo de rectángulos).
static void prueba_opaco_igual_que_mezcla(void) {
    Ruta *r = ruta_nueva();
    ruta_circulo(r, 20, 20, 12);
    ruta_rect(r, 4, 30, 20, 8);

    Lienzo *atajo = lienzo_nuevo(40, 40);
    Pintor *pa = pintor_nuevo(atajo);
    pintor_color_relleno(pa, (Color){0.4f, 0.7f, 0.2f, 1});
    pintor_rellenar(pa, r, REGLA_NO_NULA);

    Lienzo *general = lienzo_nuevo(40, 40);
    Pintor *pb = pintor_nuevo(general);
    uint8_t mascara[40 * 40];
    memset(mascara, 255, sizeof mascara);
    pintor_color_relleno(pb, (Color){0.4f, 0.7f, 0.2f, 1});
    pintor_clip_mascara(pb, mascara, 40);
    pintor_rellenar(pb, r, REGLA_NO_NULA);

    comprueba(lienzos_iguales(atajo, general),
              "opaco: el atajo coincide bit a bit con la mezcla general");
    comprueba(suma_alfa(atajo) > 0, "opaco: la escena dibuja algo");
    ruta_libre(r);
    pintor_libre(pa);
    pintor_libre(pb);
    lienzo_libre(atajo);
    lienzo_libre(general);
}

// ------------------------------------------------------------------ lienzo F32

static void prueba_lienzo_float(void) {
    Escena e = escena_f32(8, 8);
    comprueba(lienzo_formato(e.l) == LIENZO_F32, "float: el formato es F32");
    comprueba(lienzo_paso(e.l) == 8 * 16, "float: 16 bytes por píxel");
    pintor_color_relleno(e.p, (Color){0.25f, 0.5f, 0.75f, 0.8f});
    ruta_rect(e.r, 1, 1, 4, 4);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    const float *q = pixel_float(e.l, 1, 1);
    espera_float(q[0], 0.25f, 1e-5f, "float: rojo premultiplicado");
    espera_float(q[1], 0.5f, 1e-5f, "float: verde premultiplicado");
    espera_float(q[2], 0.75f, 1e-5f, "float: azul premultiplicado");
    espera_float(q[3], 0.8f, 1e-5f, "float: alfa");
    espera_float(pixel_float(e.l, 0, 0)[3], 0.0f, 0.0f, "float: fuera no hay nada");

    // La opacidad pasa por la cobertura de 8 bits: 128/255.
    lienzo_borrar(e.l);
    pintor_opacidad(e.p, 0.5f);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_float(pixel_float(e.l, 2, 2)[3], 0.8f * 128.0f / 255.0f, 1e-4f,
                 "float: la opacidad escala el alfa");

    // a_rgb compone sobre blanco: (0.2+0.2, 0.4+0.2, 0.6+0.2)*255.
    lienzo_borrar(e.l);
    pintor_opacidad(e.p, 1);
    ruta_reiniciar(e.r);
    ruta_rect(e.r, 0, 0, 8, 8);
    pintor_color_relleno(e.p, (Color){0.2f, 0.4f, 0.6f, 0.8f});
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    uint8_t rgb[8 * 8 * 3];
    lienzo_a_rgb(e.l, rgb);
    comprueba(abs((int)rgb[0] - 102) <= 1 && abs((int)rgb[1] - 153) <= 1 &&
                  abs((int)rgb[2] - 204) <= 1,
              "float: a_rgb compone sobre blanco");
    escena_libre(e);
}

// ------------------------------------------------------------------ paso

static void prueba_paso(void) {
    Lienzo *l = lienzo_nuevo_paso(4, 4, 32);
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();
    comprueba(lienzo_paso(l) == 32, "paso: se respeta el paso pedido");
    ruta_rect(r, 0, 0, 4, 4);
    pintor_rellenar(p, r, REGLA_NO_NULA);
    int relleno = 1;
    for (int y = 0; y < 4; y++)
        for (int k = 16; k < 32; k++)
            if (lienzo_datos_const(l)[(size_t)y * 32 + (size_t)k] != 0) relleno = 0;
    comprueba(relleno, "paso: los bytes de relleno siguen a cero");
    espera_alfa(l, 3, 3, 255, 0, "paso: la última columna se escribe donde toca");
    ruta_libre(r);
    pintor_libre(p);
    lienzo_libre(l);

    Lienzo *f = lienzo_nuevo_float_paso(4, 4, 80);
    comprueba(lienzo_paso(f) == 80, "paso float: se respeta el paso pedido");
    Pintor *pf = pintor_nuevo(f);
    Ruta *rf = ruta_nueva();
    ruta_rect(rf, 0, 0, 4, 4);
    pintor_color_relleno(pf, (Color){0.5f, 0.5f, 0.5f, 0.5f});
    pintor_rellenar(pf, rf, REGLA_NO_NULA);
    const float *ultimo = pixel_float(f, 3, 3);
    espera_float(ultimo[3], 0.5f, 1e-5f, "paso float: la última columna con paso 80");
    int relleno_f = 1;
    for (int y = 0; y < 4; y++)
        for (int k = 16; k < 20; k++)
            if (pixel_float(f, 0, y)[k] != 0.0f) relleno_f = 0;
    comprueba(relleno_f, "paso float: el relleno no se toca");
    ruta_libre(rf);
    pintor_libre(pf);
    lienzo_libre(f);
}

static void prueba_limpiar_zona(void) {
    Escena e = escena_u8(8, 8);
    ruta_rect(e.r, 0, 0, 8, 8);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    lienzo_limpiar_zona(e.l, (Rect){2, 2, 4, 4});
    espera_alfa(e.l, 1, 1, 255, 0, "limpiar: fuera de la zona no cambia");
    espera_alfa(e.l, 2, 2, 0, 0, "limpiar: la zona queda transparente");
    espera_alfa(e.l, 3, 3, 0, 0, "limpiar: la zona entera");
    espera_alfa(e.l, 4, 4, 255, 0, "limpiar: después de la zona no toca");
    lienzo_limpiar_zona(e.l, (Rect){-5, -5, 2, 2});
    espera_alfa(e.l, 0, 0, 0, 0, "limpiar: la zona se recorta al lienzo");
    escena_libre(e);
}

static void prueba_a_rgb(void) {
    Lienzo *l = lienzo_nuevo(2, 1);
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();
    ruta_rect(r, 0, 0, 1, 1);
    pintor_color_relleno(p, (Color){1, 0, 0, 1});
    pintor_rellenar(p, r, REGLA_NO_NULA);
    ruta_reiniciar(r);
    ruta_rect(r, 1, 0, 1, 1);
    pintor_opacidad(p, 0.5f);
    pintor_color_relleno(p, (Color){0, 0, 0, 1});
    pintor_rellenar(p, r, REGLA_NO_NULA);
    uint8_t rgb[6];
    lienzo_a_rgb(l, rgb);
    comprueba(rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 0, "a_rgb: rojo opaco tal cual");
    comprueba(rgb[3] == 127 && rgb[4] == 127 && rgb[5] == 127,
              "a_rgb: negro al 50% sobre blanco da 127");
    ruta_libre(r);
    pintor_libre(p);
    lienzo_libre(l);
}

// Filas anchas (más de 16 píxeles U8 y de 4 F32): el camino vectorizado tiene
// que coincidir con la fórmula escalar en todos los píxeles.
static void prueba_a_rgb_ancho(void) {
    enum { ANCHO = 37, ALTO = 3 };
    uint8_t rgb[ANCHO * ALTO * 3];

    Lienzo *l = lienzo_nuevo(ANCHO, ALTO);
    uint8_t *d = lienzo_datos(l);
    for (int y = 0; y < ALTO; y++)
        for (int x = 0; x < ANCHO; x++) {
            uint8_t *q = d + (size_t)y * (size_t)lienzo_paso(l) + (size_t)x * 4;
            q[0] = (uint8_t)(x * 7);
            q[1] = (uint8_t)(y * 90 + x * 3);
            q[2] = (uint8_t)(255 - x * 5);
            q[3] = (uint8_t)(x * 5 + y * 17);
        }
    lienzo_a_rgb(l, rgb);
    int bien = 1;
    for (int y = 0; y < ALTO; y++)
        for (int x = 0; x < ANCHO; x++) {
            const uint8_t *q = pixel(l, x, y);
            int a = q[3];
            int er = q[0] + 255 - a;
            int eg = q[1] + 255 - a;
            int eb = q[2] + 255 - a;
            if (er > 255) er = 255;
            if (eg > 255) eg = 255;
            if (eb > 255) eb = 255;
            const uint8_t *o = rgb + (size_t)(y * ANCHO + x) * 3;
            if (o[0] != er || o[1] != eg || o[2] != eb) bien = 0;
        }
    comprueba(bien, "a_rgb: la fila U8 vectorizada coincide con la fórmula");
    lienzo_libre(l);

    // F32: canales que pasan del blanco compuesto y alfas variadas.
    Lienzo *f = lienzo_nuevo_float(ANCHO, ALTO);
    float *fd = lienzo_datos_float(f);
    for (int y = 0; y < ALTO; y++)
        for (int x = 0; x < ANCHO; x++) {
            float *q = fd + (size_t)y * (size_t)(lienzo_paso(f) / 4) + (size_t)x * 4;
            q[0] = (float)x / 36.0f;
            q[1] = (float)y / 2.0f;
            q[2] = 1.0f - (float)x / 36.0f;
            q[3] = (float)x / 36.0f * 0.5f;
        }
    lienzo_a_rgb(f, rgb);
    bien = 1;
    for (int y = 0; y < ALTO; y++)
        for (int x = 0; x < ANCHO; x++) {
            const float *q = pixel_float(f, x, y);
            float a = q[3];
            float r = (q[0] + 1.0f - a) * 255.0f;
            float g = (q[1] + 1.0f - a) * 255.0f;
            float b = (q[2] + 1.0f - a) * 255.0f;
            if (r < 0) r = 0;
            if (r > 255) r = 255;
            if (g < 0) g = 0;
            if (g > 255) g = 255;
            if (b < 0) b = 0;
            if (b > 255) b = 255;
            const uint8_t *o = rgb + (size_t)(y * ANCHO + x) * 3;
            if (o[0] != (uint8_t)(r + 0.5f) || o[1] != (uint8_t)(g + 0.5f) ||
                o[2] != (uint8_t)(b + 0.5f))
                bien = 0;
        }
    comprueba(bien, "a_rgb: la fila F32 vectorizada coincide con la fórmula");
    lienzo_libre(f);
}

// ------------------------------------------------------------------ bandas

// El rango de filas se puede repartir en bandas: juntas dan exactamente lo
// mismo que el rango completo.
static void prueba_bandas(void) {
    Ruta *r = ruta_nueva();
    ruta_circulo(r, 10, 10, 6);

    Lienzo *completo = lienzo_nuevo(20, 20);
    Pintor *pc = pintor_nuevo(completo);
    pintor_rellenar(pc, r, REGLA_NO_NULA);

    Lienzo *bandas = lienzo_nuevo(20, 20);
    Pintor *pb = pintor_nuevo(bandas);
    pintor_rellenar_rango(pb, r, REGLA_NO_NULA, 0, 7);
    pintor_rellenar_rango(pb, r, REGLA_NO_NULA, 7, 13);
    pintor_rellenar_rango(pb, r, REGLA_NO_NULA, 13, 20);
    comprueba(lienzos_iguales(completo, bandas),
              "bandas: tres bandas dan exactamente lo mismo que el rango completo");

    // Una sola banda solo escribe sus filas, y las escribe igual.
    Lienzo *una = lienzo_nuevo(20, 20);
    Pintor *pu = pintor_nuevo(una);
    pintor_rellenar_rango(pu, r, REGLA_NO_NULA, 6, 10);
    int solo_su_banda = 1;
    for (int y = 0; y < 20; y++)
        for (int x = 0; x < 20; x++) {
            int a = pixel(una, x, y)[3];
            if (y >= 6 && y < 10) {
                if (a != pixel(completo, x, y)[3]) solo_su_banda = 0;
            } else if (a != 0) {
                solo_su_banda = 0;
            }
        }
    comprueba(solo_su_banda,
              "bandas: una banda solo escribe sus filas y coincide con el total");

    // Un rango que desborda el lienzo equivale al completo; uno vacío no toca.
    Lienzo *fuera = lienzo_nuevo(20, 20);
    Pintor *pf = pintor_nuevo(fuera);
    pintor_rellenar_rango(pf, r, REGLA_NO_NULA, -5, 100);
    comprueba(lienzos_iguales(completo, fuera),
              "bandas: un rango que desborda el lienzo dibuja todo");
    pintor_rellenar_rango(pf, r, REGLA_NO_NULA, 10, 5);
    comprueba(lienzos_iguales(completo, fuera), "bandas: un rango vacío no dibuja nada");

    // En F32 las bandas coinciden bit a bit.
    Lienzo *fc = lienzo_nuevo_float(20, 20);
    Pintor *pfc = pintor_nuevo(fc);
    pintor_color_relleno(pfc, (Color){0.3f, 0.6f, 0.9f, 0.7f});
    pintor_rellenar(pfc, r, REGLA_NO_NULA);
    Lienzo *fb = lienzo_nuevo_float(20, 20);
    Pintor *pfb = pintor_nuevo(fb);
    pintor_color_relleno(pfb, (Color){0.3f, 0.6f, 0.9f, 0.7f});
    pintor_rellenar_rango(pfb, r, REGLA_NO_NULA, 0, 7);
    pintor_rellenar_rango(pfb, r, REGLA_NO_NULA, 7, 13);
    pintor_rellenar_rango(pfb, r, REGLA_NO_NULA, 13, 20);
    comprueba(lienzos_iguales(fc, fb), "bandas float: coinciden bit a bit");

    ruta_libre(r);
    pintor_libre(pc);
    pintor_libre(pb);
    pintor_libre(pu);
    pintor_libre(pf);
    pintor_libre(pfc);
    pintor_libre(pfb);
    lienzo_libre(completo);
    lienzo_libre(bandas);
    lienzo_libre(una);
    lienzo_libre(fuera);
    lienzo_libre(fc);
    lienzo_libre(fb);
}

// La memoria de dif/dif_neg se limpia entre bandas también cuando hay
// devanados de los dos signos: el resultado por bandas coincide con el total.
static void prueba_bandas_signos(void) {
    Ruta *r = ruta_nueva();
    // Cuadrado positivo y cuadrado de sentido contrario que lo solapa.
    ruta_rect(r, 2, 2, 12, 12);
    ruta_mover(r, 8, 8);
    ruta_linea(r, 8, 18);
    ruta_linea(r, 18, 18);
    ruta_linea(r, 18, 8);
    ruta_cerrar(r);

    for (int regla = 0; regla < 2; regla++) {
        ReglaRelleno rr = regla ? REGLA_PAR_IMPAR : REGLA_NO_NULA;
        Lienzo *completo = lienzo_nuevo(24, 24);
        Pintor *pc = pintor_nuevo(completo);
        pintor_rellenar(pc, r, rr);

        Lienzo *bandas = lienzo_nuevo(24, 24);
        Pintor *pb = pintor_nuevo(bandas);
        pintor_rellenar_rango(pb, r, rr, 0, 7);
        pintor_rellenar_rango(pb, r, rr, 7, 13);
        pintor_rellenar_rango(pb, r, rr, 13, 24);
        comprueba(lienzos_iguales(completo, bandas),
                  regla ? "bandas con signos (par-impar): coinciden con el total"
                        : "bandas con signos (no nula): coinciden con el total");

        pintor_libre(pc);
        pintor_libre(pb);
        lienzo_libre(completo);
        lienzo_libre(bandas);
    }
    ruta_libre(r);
}

// La memoria de relleno que se conserva en el pintor no arrastra restos entre
// dibujos: rellenar dos formas seguidas da lo mismo que estrenar pintor.
static void prueba_memoria_reutilizada(void) {
    Ruta *grande = ruta_nueva();
    ruta_circulo(grande, 20, 20, 14);
    Ruta *pequena = ruta_nueva();
    ruta_mover(pequena, 2, 2);
    ruta_linea(pequena, 30, 8);
    ruta_linea(pequena, 8, 30);
    ruta_cerrar(pequena);

    Lienzo *a = lienzo_nuevo(40, 40);
    Pintor *pa = pintor_nuevo(a);
    pintor_rellenar(pa, grande, REGLA_NO_NULA);
    lienzo_borrar(a);
    pintor_rellenar(pa, pequena, REGLA_NO_NULA);

    Lienzo *b = lienzo_nuevo(40, 40);
    Pintor *pb = pintor_nuevo(b);
    pintor_rellenar(pb, pequena, REGLA_NO_NULA);

    comprueba(lienzos_iguales(a, b), "memoria: reutilizar el pintor no arrastra restos");
    comprueba(suma_alfa(b) > 0, "memoria: la segunda forma dibuja algo");

    // Y al revés: la forma pequeña tampoco deja restos para la grande.
    lienzo_borrar(a);
    lienzo_borrar(b);
    pintor_rellenar(pa, pequena, REGLA_NO_NULA);
    lienzo_borrar(a);
    pintor_rellenar(pa, grande, REGLA_NO_NULA);
    pintor_rellenar(pb, grande, REGLA_NO_NULA);
    comprueba(lienzos_iguales(a, b),
              "memoria: el relleno grande tras el pequeño coincide con el limpio");

    ruta_libre(grande);
    ruta_libre(pequena);
    pintor_libre(pa);
    pintor_libre(pb);
    lienzo_libre(a);
    lienzo_libre(b);
}

static void prueba_bandas_trazo(void) {
    Ruta *r = ruta_nueva();
    ruta_mover(r, 10, 10);
    ruta_linea(r, 30, 10);
    ruta_linea(r, 30, 30);

    Lienzo *completo = lienzo_nuevo(48, 48);
    Pintor *pc = pintor_nuevo(completo);
    pintor_grosor(pc, 8);
    pintor_trazar(pc, r);

    Lienzo *bandas = lienzo_nuevo(48, 48);
    Pintor *pb = pintor_nuevo(bandas);
    pintor_grosor(pb, 8);
    pintor_trazar_rango(pb, r, 0, 15);
    pintor_trazar_rango(pb, r, 15, 40);
    pintor_trazar_rango(pb, r, 40, 48);
    comprueba(lienzos_iguales(completo, bandas),
              "bandas: el trazo por bandas coincide con el trazo completo");

    ruta_libre(r);
    pintor_libre(pc);
    pintor_libre(pb);
    lienzo_libre(completo);
    lienzo_libre(bandas);
}

// Camino grande (100.000 segmentos) repartido en bandas: las bandas tienen que
// dar exactamente el mismo lienzo que el rango completo y, en modo prueba, el
// camino se aplana una sola vez por operación, no una vez por banda.
static void ruta_camino_grande(Ruta *r) {
    enum { ALTO = 2000, FRANJAS = 100, TRAMOS = 1000 };
    // Cada franja es una polilínea monótona de 1000 tramos dentro de su columna:
    // 100.000 segmentos y como mucho un cruce por franja y fila. El círculo
    // añade curvas para que el aplanado compartido también las subdivida.
    for (int s = 0; s < FRANJAS; s++) {
        double x = 2.0 * (double)s + 1.0;
        ruta_mover(r, x, 0);
        for (int k = 1; k <= TRAMOS; k++) {
            double y = (double)ALTO * (double)k / (double)TRAMOS;
            ruta_linea(r, x + ((k & 1) ? 0.25 : -0.25), y);
        }
    }
    ruta_circulo(r, 100, 1000, 40);
}

static void prueba_bandas_camino_grande(void) {
    enum { ANCHO = 200, ALTO = 2000, N_BANDAS = 10 };
    Ruta *r = ruta_nueva();
    ruta_camino_grande(r);
    comprueba(!ruta_rota(r), "camino grande: la ruta de 100.000 segmentos no se trunca");
    Rect caja = ruta_caja(r);
    comprueba(caja.y0 == 0 && caja.y1 == (double)ALTO,
              "camino grande: la caja cubre todo el alto");

    Lienzo *completo = lienzo_nuevo(ANCHO, ALTO);
    Pintor *pc = pintor_nuevo(completo);
#ifdef ANACLETO_PRUEBAS
    raster_pruebas_reiniciar();
#endif
    pintor_rellenar(pc, r, REGLA_NO_NULA);
#ifdef ANACLETO_PRUEBAS
    comprueba(raster_pruebas_aplanados() == 1,
              "camino grande: el rango completo aplana una vez");
    // Repetir sobre la misma ruta no vuelve a aplanar (en otro lienzo, para no
    // cambiar el que se compara después).
    raster_pruebas_reiniciar();
    Lienzo *otro = lienzo_nuevo(ANCHO, ALTO);
    Pintor *po = pintor_nuevo(otro);
    pintor_rellenar_rango(po, r, REGLA_NO_NULA, 0, ALTO / 2);
    comprueba(raster_pruebas_aplanados() == 0,
              "camino grande: volver a dibujar reutiliza el aplanado");
    pintor_libre(po);
    lienzo_libre(otro);
#endif
    comprueba(suma_alfa(completo) > 0, "camino grande: el rango completo dibuja algo");

    // Bandas pedidas por rango de filas, en una ruta nueva para partir de cero.
    Ruta *r2 = ruta_nueva();
    ruta_camino_grande(r2);
    Lienzo *bandas = lienzo_nuevo(ANCHO, ALTO);
    Pintor *pb = pintor_nuevo(bandas);
#ifdef ANACLETO_PRUEBAS
    raster_pruebas_reiniciar();
#endif
    for (int b = 0; b < N_BANDAS; b++)
        pintor_rellenar_rango(pb, r2, REGLA_NO_NULA, b * ALTO / N_BANDAS,
                              (b + 1) * ALTO / N_BANDAS);
    comprueba(lienzos_iguales(completo, bandas),
              "camino grande: las bandas por rango coinciden con el rango completo");
#ifdef ANACLETO_PRUEBAS
    comprueba(raster_pruebas_aplanados() == 1,
              "camino grande: las 10 bandas aplanan una sola vez");
#endif

    // Bandas por recorte, que es como las reparte dispositivo.c: un pintor por
    // banda con el recorte de su franja.
    Ruta *r3 = ruta_nueva();
    ruta_camino_grande(r3);
    Lienzo *recortadas = lienzo_nuevo(ANCHO, ALTO);
    Pintor *pr = pintor_nuevo(recortadas);
#ifdef ANACLETO_PRUEBAS
    raster_pruebas_reiniciar();
#endif
    for (int b = 0; b < N_BANDAS; b++) {
        pintor_clip_reiniciar(pr);
        pintor_clip_rect(pr, (Rect){0, b * ALTO / N_BANDAS, ANCHO, (b + 1) * ALTO / N_BANDAS});
        pintor_rellenar(pr, r3, REGLA_NO_NULA);
    }
    comprueba(lienzos_iguales(completo, recortadas),
              "camino grande: el recorte por banda coincide con el rango completo");
#ifdef ANACLETO_PRUEBAS
    comprueba(raster_pruebas_aplanados() == 1,
              "camino grande: el recorte por banda aplana una sola vez");
#endif

    ruta_libre(r);
    ruta_libre(r2);
    ruta_libre(r3);
    pintor_libre(pc);
    pintor_libre(pb);
    pintor_libre(pr);
    lienzo_libre(completo);
    lienzo_libre(bandas);
    lienzo_libre(recortadas);
}

// ------------------------------------------------------------------ main

// DIAGNÓSTICO TEMPORAL: compara el ráster con una referencia ingenua 4x4 del
// mismo contorno (varios subcaminos cerrados, regla no nula).
typedef struct {
    const Punto *v;
    int n;
} DiagSub;

static int diag_w(const DiagSub *s, int ns, double px, double py) {
    int d = 0;
    for (int k = 0; k < ns; k++)
        for (int i = 0; i < s[k].n; i++) {
            Punto a = s[k].v[i], b = s[k].v[(i + 1) % s[k].n];
            if ((a.y > py) != (b.y > py)) {
                double xc = a.x + (py - a.y) * (b.x - a.x) / (b.y - a.y);
                if (xc > px) d += a.y < b.y ? 1 : -1;
            }
        }
    return d;
}

static int diag_fila = -1;  // fila cuyos cruces se vuelcan (si >= 0)

static void diag_compara(const char *nombre, int ancho, int alto, const DiagSub *s, int ns) {
    Lienzo *l = lienzo_nuevo(ancho, alto);
    Pintor *p = pintor_nuevo(l);
    Ruta *r = ruta_nueva();
    for (int k = 0; k < ns; k++) {
        ruta_mover(r, s[k].v[0].x, s[k].v[0].y);
        for (int i = 1; i < s[k].n; i++) ruta_linea(r, s[k].v[i].x, s[k].v[i].y);
        ruta_cerrar(r);
    }
#ifdef ANACLETO_PRUEBAS
    if (diag_fila >= 0) raster_pruebas_pedir_fila(diag_fila);
#endif
    pintor_rellenar(p, r, REGLA_NO_NULA);
#ifdef ANACLETO_PRUEBAS
    if (diag_fila >= 0) {
        double xa[64], xb[64];
        int ya[64], yb[64], dir[64];
        int nc = raster_pruebas_cruces(xa, xb, ya, yb, dir, 64);
        printf("  cruces de la fila %d (%d):\n", diag_fila, nc);
        for (int i = 0; i < nc; i++)
            printf("    [%d] x %.2f..%.2f y %d..%d dir %d\n", i, xa[i], xb[i], ya[i], yb[i],
                   dir[i]);
    }
#endif
    printf("diag %s\n", nombre);
    long suma = 0, suma_ref = 0;
    for (int y = 0; y < alto; y++) {
        long fa = 0, fr = 0;
        int nm = 0, mx[10], ma[10], mr[10];
        for (int x = 0; x < ancho; x++) {
            int ref = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++)
                    if (diag_w(s, ns, x + (sx + 0.5) / 4, y + (sy + 0.5) / 4) != 0) ref++;
            ref = ref * 255 / 16;
            int alfa = pixel(l, x, y)[3];
            fa += alfa;
            fr += ref;
            if (abs(alfa - ref) > 80) {
                if (nm < 10) {
                    mx[nm] = x;
                    ma[nm] = alfa;
                    mr[nm] = ref;
                }
                nm++;
            }
        }
        suma += fa;
        suma_ref += fr;
        if (nm) {
            printf("  y=%2d alfa %5ld ref %5ld:", y, fa, fr);
            for (int i = 0; i < nm && i < 10; i++) printf(" %d(%d/%d)", mx[i], ma[i], mr[i]);
            printf("%s\n", nm > 10 ? " ..." : "");
        }
    }
    printf("  suma alfa %ld, referencia %ld\n", suma, suma_ref);
    ruta_libre(r);
    pintor_libre(p);
    lienzo_libre(l);
}

static void prueba_diag(void) {
    const double pi = 3.14159265358979323846;
    // 1. Disco del extremo redondo: abanico del centro y k+1 puntos.
    {
        double h = 4, paso = 2 * acos(1 - 0.1 / h);
        int k = (int)ceil(2 * pi / paso);
        Punto v[64];
        int n = 0;
        v[n++] = (Punto){16, 16};
        for (int j = 0; j <= k; j++)
            v[n++] = (Punto){16 + h * cos(2 * pi * j / k), 16 + h * sin(2 * pi * j / k)};
        DiagSub s = {v, n};
        diag_fila = 15;
        diag_compara("disco r=4 en (16,16)", 32, 32, &s, 1);
        diag_fila = -1;
    }
    // 2. Unión redonda del codo (10,10)-(30,10)-(30,30), grosor 8.
    {
        double h = 4, paso = 2 * acos(1 - 0.1 / h);
        int k = (int)ceil((pi / 2) / paso);
        Punto a[4] = {{10, 15}, {30, 15}, {30, 5}, {10, 5}};
        Punto b[4] = {{25, 10}, {25, 30}, {35, 30}, {35, 10}};
        Punto u[64];
        int n = 0;
        u[n++] = (Punto){30, 10};
        for (int j = 0; j <= k; j++) {
            double ang = -pi / 2 + (pi / 2) * j / k;
            u[n++] = (Punto){30 + h * cos(ang), 10 + h * sin(ang)};
        }
        DiagSub s[3] = {{a, 4}, {b, 4}, {u, n}};
        diag_fila = 7;
        diag_compara("union redonda codo", 40, 40, s, 3);
        diag_fila = -1;
    }
    // 3. Rectángulo 8x4 girado 45 grados.
    {
        double c = sqrt(0.5);
        Punto v[4];
        double x[4] = {0, 8, 8, 0}, y[4] = {0, 0, 4, 4};
        for (int i = 0; i < 4; i++)
            v[i] = (Punto){c * x[i] - c * y[i] + 8, c * x[i] + c * y[i] + 8};
        DiagSub s = {v, 4};
        diag_compara("rect girado 45", 32, 32, &s, 1);
    }
    // 4. Caja de una ruta con curva no finita.
    {
        Ruta *r = ruta_nueva();
        ruta_mover(r, 4, 4);
        ruta_curva(r, INFINITY, 4, NAN, 4, 28, 4);
        Rect c = ruta_caja(r);
        printf("diag curva no finita: caja %g %g %g %g\n", c.x0, c.y0, c.x1, c.y1);
        ruta_libre(r);
    }
}

static void prueba_bandas_roseta(void) {
    Ruta *r = ruta_nueva();
    const int n = 80;
    const double tau = 6.28318530717958647692;
    for (int i = 0; i < n; i++) {
        double t0 = tau * (double)i / (double)n;
        double t1 = tau * (double)(i + 1) / (double)n;
        double tm = 0.5 * (t0 + t1);
        double r0 = 70.0 + 22.0 * sin(5.0 * t0);
        double r1 = 70.0 + 22.0 * sin(5.0 * t1);
        double rm = 70.0 + 26.0 * sin(5.0 * tm + 0.3);
        double x0 = 100.0 + r0 * cos(t0), y0 = 100.0 + r0 * sin(t0);
        double x1 = 100.0 + r1 * cos(t1), y1 = 100.0 + r1 * sin(t1);
        double cx1 = 100.0 + rm * cos(t0 + (t1 - t0) * 0.33);
        double cy1 = 100.0 + rm * sin(t0 + (t1 - t0) * 0.33);
        double cx2 = 100.0 + rm * cos(t0 + (t1 - t0) * 0.67);
        double cy2 = 100.0 + rm * sin(t0 + (t1 - t0) * 0.67);
        if (i == 0) ruta_mover(r, x0, y0);
        ruta_curva(r, cx1, cy1, cx2, cy2, x1, y1);
    }
    ruta_cerrar(r);

    Lienzo *completo = lienzo_nuevo(200, 200);
    Pintor *pc = pintor_nuevo(completo);
    pintor_color_relleno(pc, (Color){0.2f, 0.5f, 0.7f, 1.0f});
    pintor_rellenar(pc, r, REGLA_NO_NULA);

    Lienzo *bandas = lienzo_nuevo(200, 200);
    Pintor *pb = pintor_nuevo(bandas);
    pintor_color_relleno(pb, (Color){0.2f, 0.5f, 0.7f, 1.0f});
    for (int b = 0; b < 8; b++)
        pintor_rellenar_rango(pb, r, REGLA_NO_NULA, b * 25, (b + 1) * 25);

    comprueba(lienzos_iguales(completo, bandas),
              "bandas roseta: 8 bandas con recorte en Y coinciden bit a bit con el completo");
    pintor_libre(pc);
    pintor_libre(pb);
    lienzo_libre(completo);
    lienzo_libre(bandas);
    ruta_libre(r);
}

static void prueba_union_enorme(void) {
    Escena e = escena_u8(64, 64);
    pintor_color_trazo(e.p, (Color){0, 0, 1, 1});
    pintor_union(e.p, UNION_REDONDA);
    pintor_grosor(e.p, 1e24);
    ruta_mover(e.r, 10, 10);
    ruta_linea(e.r, 50, 10);
    ruta_linea(e.r, 50, 50);
    pintor_trazar(e.p, e.r);
    // Con extremo recto (butt cap), quedan libres tres esquinas fuera del ancho
    // de cada segmento y fuera del cuadrante de la unión redonda en (50,10).
    espera_alfa(e.l, 30, 5, 255, 0, "union_enorme: tramo horizontal 1e24");
    espera_alfa(e.l, 5, 30, 255, 0, "union_enorme: tramo vertical 1e24");
    espera_alfa(e.l, 58, 4, 255, 0, "union_enorme: cuadrante de unión redonda");
    espera_alfa(e.l, 5, 5, 0, 0, "union_enorme: esquina exterior vacía");
    espera_alfa(e.l, 5, 55, 0, 0, "union_enorme: esquina inferior izquierda vacía");
    espera_alfa(e.l, 58, 55, 0, 0, "union_enorme: esquina inferior derecha vacía");

    // Rectángulo con coordenadas enormes (±1e24): rect_subcamino debe rechazarlo
    // antes del cast a int y caer al relleno general sin UBSan.
    lienzo_borrar(e.l);
    ruta_reiniciar(e.r);
    ruta_mover(e.r, -1e24, -1e24);
    ruta_linea(e.r, 1e24, -1e24);
    ruta_linea(e.r, 1e24, 1e24);
    ruta_linea(e.r, -1e24, 1e24);
    ruta_cerrar(e.r);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    comprueba(suma_alfa(e.l) == 64 * 64 * 255,
              "union_enorme: rect 1e24 no desborda en rect_subcamino");
    escena_libre(e);
}

static void prueba_guion_lejano(void) {
    const double patron[2] = {3, 2};
    Escena e = escena_u8(128, 64);
    pintor_grosor(e.p, 1);
    pintor_guion(e.p, patron, 2, 0);
    for (int k = 0; k < 8; k++) {
        double y = 8.0 + 7.0 * k;
        ruta_mover(e.r, 10, y);
        ruta_linea(e.r, 1e9, y);
    }
    double t0 = ahora();
    pintor_trazar(e.p, e.r);
    double dt = ahora() - t0;
    comprueba(dt < 0.05, "guion_lejano: 8 líneas a 1e9 terminan al momento");
    comprueba(suma_alfa(e.l) > 0, "guion_lejano: dibuja el tramo visible");
    // Con [3 2] fase 0 empezando en x=10, x=11 está encendido y x=14 apagado.
    comprueba(pixel(e.l, 11, 8)[3] > 0 && pixel(e.l, 14, 8)[3] == 0,
              "guion_lejano: respeta el patrón en el tramo visible");

    // Línea que entra desde lejos por la izquierda: el salto de fase O(1)
    // debe mantener el patrón exacto en la parte visible.
    Lienzo *ref = lienzo_nuevo(128, 32);
    Pintor *pr = pintor_nuevo(ref);
    Ruta *rr = ruta_nueva();
    pintor_grosor(pr, 2);
    pintor_guion(pr, patron, 2, 0);
    ruta_mover(rr, -100, 16);
    ruta_linea(rr, 100, 16);
    pintor_trazar(pr, rr);

    Lienzo *far = lienzo_nuevo(128, 32);
    Pintor *pf = pintor_nuevo(far);
    Ruta *rf = ruta_nueva();
    pintor_grosor(pf, 2);
    pintor_guion(pf, patron, 2, 0);
    ruta_mover(rf, -100000000, 16);
    ruta_linea(rf, 100, 16);
    t0 = ahora();
    pintor_trazar(pf, rf);
    dt = ahora() - t0;
    comprueba(dt < 0.05, "guion_lejano: entrada desde -1e8 termina al momento");
    comprueba(lienzos_iguales(ref, far),
              "guion_lejano: fase preservada al entrar desde lejos (1e8 es múltiplo de 5)");
    ruta_libre(rr);
    pintor_libre(pr);
    lienzo_libre(ref);
    ruta_libre(rf);
    pintor_libre(pf);
    lienzo_libre(far);
    escena_libre(e);
}

static void prueba_deforme(void) {
    // Escala anisótropa (2, 0, 0, 0.5): un punto con extremo redondo y grosor 10
    // en usuario debe producir una elipse de semiejes 10 (en X) y 2.5 (en Y).
    Escena e = escena_u8(64, 64);
    pintor_matriz(e.p, (Matriz){2.0, 0, 0, 0.5, 32, 32});
    pintor_grosor(e.p, 10.0);
    pintor_extremo(e.p, EXTREMO_REDONDO);
    ruta_mover(e.r, 0, 0);
    ruta_linea(e.r, 0, 0);
    pintor_trazar(e.p, e.r);
    espera_alfa(e.l, 32, 32, 255, 0, "deforme elipse: centro lleno");
    espera_alfa(e.l, 40, 32, 255, 0, "deforme elipse: dentro en X (semieje 10)");
    espera_alfa(e.l, 44, 32, 0, 0, "deforme elipse: fuera en X");
    espera_alfa(e.l, 32, 36, 0, 0, "deforme elipse: fuera en Y (semieje 2.5)");
    escena_libre(e);

    // Trazo horizontal bajo escala (2, 0, 0, 0.5): grosor en Y debe ser 10*0.5 = 5,
    // no 10*sqrt(det) = 10.
    Escena h = escena_u8(64, 64);
    pintor_matriz(h.p, (Matriz){2.0, 0, 0, 0.5, 0, 32});
    pintor_grosor(h.p, 10.0);
    ruta_mover(h.r, 5, 0);
    ruta_linea(h.r, 25, 0);
    pintor_trazar(h.p, h.r);
    espera_alfa(h.l, 30, 32, 255, 0, "deforme horizontal: centro lleno");
    espera_alfa(h.l, 30, 36, 0, 0, "deforme horizontal: alto Y = 5, no 10");
    escena_libre(h);

    // Inclinación (1, 0, 1.5, 1): un trazo vertical en usuario se inclina y
    // su extremo recto sigue siendo horizontal.
    Escena s = escena_u8(64, 64);
    pintor_matriz(s.p, (Matriz){1.0, 0, 1.5, 1.0, 16, 32});
    pintor_grosor(s.p, 10.0);
    pintor_extremo(s.p, EXTREMO_RECTO);
    ruta_mover(s.r, 0, -10);
    ruta_linea(s.r, 0, 10);
    pintor_trazar(s.p, s.r);
    espera_alfa(s.l, 16, 32, 255, 0, "deforme shear: centro lleno");
    espera_alfa(s.l, 31, 41, 255, 0, "deforme shear: desplazado en X por inclinación");
    espera_alfa(s.l, 16, 41, 0, 0, "deforme shear: no queda recto en X=16");
    escena_libre(s);
}

static void prueba_roseta_trazo_sin_franjas(void) {
    // Roseta de 300 curvas trazada con grosor 0.8 (n_act > 128 en filas centrales):
    // fuera del radio máximo no puede quedar ninguna franja horizontal fugada.
    Ruta *r = ruta_nueva();
    const int n = 300;
    const double tau = 6.28318530717958647692;
    for (int i = 0; i < n; i++) {
        double t0 = tau * (double)i / (double)n;
        double t1 = tau * (double)(i + 1) / (double)n;
        double rm = 70.0 * cos(7.0 * 0.5 * (t0 + t1));
        double r0 = 70.0 * cos(7.0 * t0);
        double r1 = 70.0 * cos(7.0 * t1);
        double x0 = 100.0 + r0 * cos(t0), y0 = 100.0 + r0 * sin(t0);
        double x1 = 100.0 + r1 * cos(t1), y1 = 100.0 + r1 * sin(t1);
        double cx1 = 100.0 + rm * cos(t0 + (t1 - t0) * 0.33);
        double cy1 = 100.0 + rm * sin(t0 + (t1 - t0) * 0.33);
        double cx2 = 100.0 + rm * cos(t0 + (t1 - t0) * 0.67);
        double cy2 = 100.0 + rm * sin(t0 + (t1 - t0) * 0.67);
        if (i == 0) ruta_mover(r, x0, y0);
        ruta_curva(r, cx1, cy1, cx2, cy2, x1, y1);
    }
    ruta_cerrar(r);

    Escena e = escena_u8(200, 200);
    pintor_grosor(e.p, 0.8);
    pintor_color_trazo(e.p, (Color){0.12f, 0.05f, 0.25f, 1.0f});
    pintor_trazar(e.p, r);

    int fugas = 0;
    for (int y = 0; y < 200; y++) {
        for (int x = 175; x < 200; x++)
            if (pixel(e.l, x, y)[3] != 0) fugas++;
        for (int x = 0; x < 25; x++)
            if (pixel(e.l, x, y)[3] != 0) fugas++;
    }
    comprueba(suma_alfa(e.l) > 0, "roseta trazo 300: dibuja la roseta");
    comprueba(fugas == 0, "roseta trazo 300: cero franjas horizontales fuera del radio");
    escena_libre(e);
    ruta_libre(r);
}

static void prueba_puentes_subfilas(void) {
    // Camino con >= PUENTES_MIN_CMD comandos y puentes opuestos que se cancelan,
    // dejando una franja horizontal de media fila [4, 28] x [10.0, 10.5].
    // Con SY=4 subfilas por píxel la fila 10 debe cubrirse al 50% (alfa ~128),
    // en vez de desaparecer como ocurría al muestrear solo y=10.5.
    Ruta *r = ruta_nueva();
    ruta_mover(r, 4.0, 10.0);
    ruta_linea(r, 28.0, 10.0);
    ruta_linea(r, 28.0, 10.5);
    ruta_linea(r, 16.0, 10.5);
    for (int i = 0; i < 25000; i++) {
        ruta_linea(r, 16.0, 14.0);
        ruta_linea(r, 16.0, 10.5);
    }
    ruta_linea(r, 4.0, 10.5);
    ruta_cerrar(r);

    Escena e = escena_u8(32, 24);
    pintor_color_relleno(e.p, (Color){1.0f, 0.0f, 0.0f, 1.0f});
    pintor_rellenar(e.p, r, REGLA_NO_NULA);
    espera_alfa(e.l, 10, 10, 128, 1, "puentes SY=4: media fila superior cubierta al 50%");
    espera_alfa(e.l, 10, 9, 0, 0, "puentes SY=4: fila superior vacía");
    espera_alfa(e.l, 10, 11, 0, 0, "puentes SY=4: fila inferior vacía");
    espera_alfa(e.l, 16, 12, 0, 0, "puentes SY=4: puentes cancelados sin residuo");
    escena_libre(e);
    ruta_libre(r);
}

static void prueba_guion_impar_repetido(void) {
    // Un patrón impar [10, 4, 20] debe repetirse como [10, 4, 20, 10, 4, 20]
    // (periodo 68): ON [0,10), OFF [10,14), ON [14,34), OFF [34,44),
    // ON [44,48), OFF [48,68), ON [68,78), OFF [78,80).
    // Si por error se duplica solo el primer elemento ([10,4,20,10], periodo 44),
    // entonces [44,54) y [58,78) quedarían encendidos.
    static const double patron[3] = {10, 4, 20};
    Escena e = escena_u8(96, 32);
    pintor_grosor(e.p, 6);
    pintor_extremo(e.p, EXTREMO_RECTO);
    pintor_guion(e.p, patron, 3, 0);
    ruta_mover(e.r, 0, 16);
    ruta_linea(e.r, 80, 16);
    pintor_trazar(e.p, e.r);
    espera_alfa(e.l, 46, 16, 255, 0, "guion impar [10,4,20]: ON en [44,48)");
    espera_alfa(e.l, 51, 16, 0, 0, "guion impar [10,4,20]: OFF en [48,68) (x=51)");
    espera_alfa(e.l, 60, 16, 0, 0, "guion impar [10,4,20]: OFF en [48,68) (x=60)");
    espera_alfa(e.l, 72, 16, 255, 0, "guion impar [10,4,20]: ON en [68,78)");
    escena_libre(e);
}

static void prueba_devanado_trazos(void) {
    // 1. Solape punto+guion [0, 10, 16, 10] con extremo redondo y grosor 16
    //    (radio 8). Punto en x=10 cubre [2,18]; guion [20,36] con casquete
    //    izquierdo cubre desde x=12. El solape [12,18] debe quedar opaco.
    static const double patron[4] = {0, 10, 16, 10};
    Escena d = escena_u8(48, 32);
    pintor_grosor(d.p, 16);
    pintor_extremo(d.p, EXTREMO_REDONDO);
    pintor_guion(d.p, patron, 4, 0);
    ruta_mover(d.r, 10, 16);
    ruta_linea(d.r, 40, 16);
    pintor_trazar(d.p, d.r);
    espera_alfa(d.l, 10, 16, 255, 0, "devanado trazo: centro del punto");
    espera_alfa(d.l, 15, 16, 255, 0, "devanado trazo: solape punto+guion sin agujero");
    espera_alfa(d.l, 28, 16, 255, 0, "devanado trazo: interior del guion");
    escena_libre(d);

    // 2. Trazo cerrado de dos puntos (m l h) con extremo recto y unión redonda
    //    de grosor 20 (radio 10): los giros de 180° en (18,24) y (46,24) deben
    //    tener el mismo devanado negativo que el cuerpo del segmento.
    Escena c = escena_u8(64, 48);
    pintor_grosor(c.p, 20);
    pintor_extremo(c.p, EXTREMO_RECTO);
    pintor_union(c.p, UNION_REDONDA);
    ruta_mover(c.r, 18, 24);
    ruta_linea(c.r, 46, 24);
    ruta_cerrar(c.r);
    pintor_trazar(c.p, c.r);
    espera_alfa(c.l, 13, 24, 255, 0, "devanado trazo: casquete redondo 180 izq");
    espera_alfa(c.l, 51, 24, 255, 0, "devanado trazo: casquete redondo 180 der");
    espera_alfa(c.l, 32, 24, 255, 0, "devanado trazo: cuerpo central m l h");
    escena_libre(c);

    // 3. Giro a la izquierda (cruz > 0): (10,30)->(40,30)->(40,54) con grosor 16
    //    (h=8), d0=(1,0), d1=(0,1), cruz=+1>0, lado=-1, o0=(40,22), o1=(48,30).
    //    Un segundo segmento (30,16)->(54,40) en el mismo camino cruza (42,28)
    //    (dentro del inglete, bisel y arco): no debe cancelarse a blanco.
    static const TipoUnion uniones[3] = {UNION_MITER, UNION_BISEL, UNION_REDONDA};
    static const char *nombres[3] = {
        "devanado trazo: cruz>0 solapado (miter)",
        "devanado trazo: cruz>0 solapado (bisel)",
        "devanado trazo: cruz>0 solapado (redonda)",
    };
    for (int i = 0; i < 3; i++) {
        Escena e = escena_u8(64, 64);
        pintor_grosor(e.p, 16);
        pintor_union(e.p, uniones[i]);
        ruta_mover(e.r, 10, 30);
        ruta_linea(e.r, 40, 30);
        ruta_linea(e.r, 40, 54);
        ruta_mover(e.r, 30, 16);
        ruta_linea(e.r, 54, 40);
        pintor_trazar(e.p, e.r);
        espera_alfa(e.l, 42, 28, 255, 0, nombres[i]);
        escena_libre(e);
    }
}

static void prueba_trazo_ida_y_vuelta(void) {
    const double k = 0.5523, rad = 200.0;
    const double x0 = 50.0 + rad, y0 = 50.0;
    const double x1 = 50.0 + rad, y1 = 50.0 + rad * k;
    const double x2 = 50.0 + rad * k, y2 = 50.0 + rad;
    const double x3 = 50.0, y3 = 50.0 + rad;

    // 1. Arco cúbico que va y vuelve 1000 veces (r->n >= 64, con deduplicación):
    //    debe coincidir byte a byte con un único rebote (m c c S, r->n < 64,
    //    sin deduplicación) para los tres pares extremo+unión.
    static const struct {
        TipoExtremo ext;
        TipoUnion uni;
        const char *nombre;
    } casos[3] = {
        {EXTREMO_REDONDO, UNION_REDONDA, "ida y vuelta: redondo/redonda"},
        {EXTREMO_CUADRADO, UNION_MITER, "ida y vuelta: cuadrado/miter"},
        {EXTREMO_RECTO, UNION_MITER, "ida y vuelta: recto/miter"},
    };
    for (int i = 0; i < 3; i++) {
        Escena ref = escena_u8(280, 280);
        pintor_grosor(ref.p, 6);
        pintor_extremo(ref.p, casos[i].ext);
        pintor_union(ref.p, casos[i].uni);
        ruta_mover(ref.r, x0, y0);
        ruta_curva(ref.r, x1, y1, x2, y2, x3, y3);
        ruta_curva(ref.r, x2, y2, x1, y1, x0, y0);
        ruta_curva(ref.r, x1, y1, x2, y2, x3, y3);
        pintor_trazar(ref.p, ref.r);

        Escena rep = escena_u8(280, 280);
        pintor_grosor(rep.p, 6);
        pintor_extremo(rep.p, casos[i].ext);
        pintor_union(rep.p, casos[i].uni);
        ruta_mover(rep.r, x0, y0);
        ruta_curva(rep.r, x1, y1, x2, y2, x3, y3);
        for (int j = 0; j < 500; j++) {
            ruta_curva(rep.r, x2, y2, x1, y1, x0, y0);
            ruta_curva(rep.r, x1, y1, x2, y2, x3, y3);
        }
        pintor_trazar(rep.p, rep.r);

        comprueba(lienzos_iguales(ref.l, rep.l), casos[i].nombre);
        comprueba(suma_alfa(rep.l) > 0, "ida y vuelta: pinta cobertura");
        escena_libre(ref);
        escena_libre(rep);
    }

    // 2. Trazo cerrado de ida y vuelta (r->n = 102 >= 64, con deduplicación):
    //    debe coincidir byte a byte con m c c h S (r->n = 4 < 64) sin NaN ni
    //    exceso de cobertura.
    Escena c_ref = escena_u8(280, 280);
    pintor_grosor(c_ref.p, 6);
    pintor_extremo(c_ref.p, EXTREMO_REDONDO);
    pintor_union(c_ref.p, UNION_REDONDA);
    ruta_mover(c_ref.r, x0, y0);
    ruta_curva(c_ref.r, x1, y1, x2, y2, x3, y3);
    ruta_curva(c_ref.r, x2, y2, x1, y1, x0, y0);
    ruta_cerrar(c_ref.r);
    pintor_trazar(c_ref.p, c_ref.r);

    Escena c_rep = escena_u8(280, 280);
    pintor_grosor(c_rep.p, 6);
    pintor_extremo(c_rep.p, EXTREMO_REDONDO);
    pintor_union(c_rep.p, UNION_REDONDA);
    ruta_mover(c_rep.r, x0, y0);
    ruta_curva(c_rep.r, x1, y1, x2, y2, x3, y3);
    for (int j = 0; j < 50; j++) {
        ruta_curva(c_rep.r, x2, y2, x1, y1, x0, y0);
        if (j + 1 < 50) ruta_curva(c_rep.r, x1, y1, x2, y2, x3, y3);
    }
    ruta_cerrar(c_rep.r);
    pintor_trazar(c_rep.p, c_rep.r);

    comprueba(lienzos_iguales(c_ref.l, c_rep.l), "ida y vuelta cerrado: igual a m c c h S");
    escena_libre(c_ref);
    escena_libre(c_rep);
}

static void prueba_giro_180_sin_saliente(void) {
    // Trazo cerrado de 2 puntos (giro de 180° en ambos extremos, ISO 32000-1
    // §8.4.3.4): ni miter ni bisel deben añadir saliente cuadrado +h; redonda
    // conserva el semicírculo.
    static const struct {
        TipoUnion uni;
        int espera_ext;
        const char *nombre;
    } casos[3] = {
        {UNION_MITER, 0, "giro 180 miter"},
        {UNION_BISEL, 0, "giro 180 bisel"},
        {UNION_REDONDA, 1, "giro 180 redonda"},
    };
    for (int i = 0; i < 3; i++) {
        Escena e = escena_u8(60, 40);
        pintor_grosor(e.p, 10.0);
        pintor_union(e.p, casos[i].uni);
        pintor_extremo(e.p, EXTREMO_RECTO);
        ruta_mover(e.r, 20.0, 20.0);
        ruta_linea(e.r, 40.0, 20.0);
        ruta_cerrar(e.r);
        pintor_trazar(e.p, e.r);
        espera_alfa(e.l, 30, 20, 255, 0, casos[i].nombre);
        if (casos[i].espera_ext) {
            comprueba(pixel(e.l, 42, 20)[3] > 200, "giro 180 redonda: pinta cap derecho");
            comprueba(pixel(e.l, 18, 20)[3] > 200, "giro 180 redonda: pinta cap izquierdo");
        } else {
            espera_alfa(e.l, 42, 20, 0, 0, casos[i].nombre);
            espera_alfa(e.l, 18, 20, 0, 0, casos[i].nombre);
        }
        escena_libre(e);
    }
}

static void prueba_a_rgb_paralelo(void) {
    // 512x512 >= 262144: ejercita tanto la ruta SIMD como las bandas paralelas
    // de lienzo_a_rgb().
    const int w = 512, h = 512;
    Lienzo *l = lienzo_nuevo(w, h);
    uint8_t *datos = lienzo_datos(l);
    int paso = lienzo_paso(l);
    uint8_t *rgb = malloc((size_t)w * (size_t)h * 3u);
    comprueba(datos != NULL && rgb != NULL, "a_rgb_paralelo: reserva memoria");
    if (datos && rgb) {
        for (int y = 0; y < h; y++) {
            uint8_t *fila = datos + (size_t)y * (size_t)paso;
            for (int x = 0; x < w; x++) {
                int k = (x + y) & 3;
                uint8_t a = (k == 0) ? 0 : (k == 1) ? 128 : (k == 2) ? 255 : (uint8_t)((x * 7 + y) & 255);
                fila[4 * x + 0] = (uint8_t)((x * 3) & 255);
                fila[4 * x + 1] = (uint8_t)((y * 5) & 255);
                fila[4 * x + 2] = (uint8_t)((x + y) & 255);
                fila[4 * x + 3] = a;
            }
        }
        lienzo_a_rgb(l, rgb);
        int difs = 0;
        for (int y = 0; y < h && difs == 0; y++) {
            const uint8_t *fila = datos + (size_t)y * (size_t)paso;
            for (int x = 0; x < w; x++) {
                int a = fila[4 * x + 3];
                int er = fila[4 * x + 0] + 255 - a;
                int eg = fila[4 * x + 1] + 255 - a;
                int eb = fila[4 * x + 2] + 255 - a;
                if (er > 255) er = 255;
                if (eg > 255) eg = 255;
                if (eb > 255) eb = 255;
                const uint8_t *o = rgb + ((size_t)y * (size_t)w + (size_t)x) * 3u;
                if (o[0] != er || o[1] != eg || o[2] != eb) {
                    difs++;
                    break;
                }
            }
        }
        comprueba(difs == 0, "a_rgb_paralelo: coincide byte a byte con escalar");
    }
    free(rgb);
    lienzo_libre(l);
}

static void prueba_vueltas_65536(void) {
    // 65,536 rectángulos idénticos superpuestos: ejercita la fusión por
    // multiplicidad int32_t (65536 > 127) en puentes_construir_edges().
    Escena e = escena_u8(32, 32);
    for (int i = 0; i < 65536; i++) ruta_rect(e.r, 4, 4, 24, 24);
    pintor_rellenar(e.p, e.r, REGLA_NO_NULA);
    espera_alfa(e.l, 16, 16, 255, 0, "vueltas_65536: interior relleno");
    espera_alfa(e.l, 0, 0, 0, 0, "vueltas_65536: exterior vacío");
    comprueba(suma_alfa(e.l) == 24 * 24 * 255, "vueltas_65536: área exacta");
    escena_libre(e);
}

static void prueba_guiones_empiezan(void) {
    // 4,000 subcaminos de longitud 0.0055 < guion[0] = 0.006 con periodo
    // microscópico [0.006, 0.006] fase 0 y extremo recto: todos empiezan en
    // el tramo encendido y deben pintarse con opacidad plena (duty = 1.0).
    Escena e = escena_u8(32, 80);
    double guion[2] = {0.006, 0.006};
    pintor_guion(e.p, guion, 2, 0.0);
    pintor_extremo(e.p, EXTREMO_RECTO);
    pintor_grosor(e.p, 20.0);
    for (int i = 0; i < 4000; i++) {
        double x = 10.0 + (double)i * 0.0005;
        ruta_mover(e.r, x, 40.0);
        ruta_linea(e.r, x + 0.0055, 40.0);
    }
    pintor_trazar(e.p, e.r);
    espera_alfa(e.l, 11, 40, 255, 1, "guiones_empiezan: subcaminos cortos a duty 1.0");
    escena_libre(e);
}

static void prueba_guiones_mixto(void) {
    // Mezcla de 1 línea larga (len 40 >= 4*0.012 -> duty 0.5) y 4,000
    // subcaminos cortos (len 0.0055 <= 0.006 -> duty 1.0) en el mismo trazo.
    Escena e = escena_u8(80, 80);
    double guion[2] = {0.006, 0.006};
    pintor_guion(e.p, guion, 2, 0.0);
    pintor_extremo(e.p, EXTREMO_RECTO);
    pintor_grosor(e.p, 20.0);
    ruta_mover(e.r, 20.0, 40.0);
    ruta_linea(e.r, 60.0, 40.0);
    for (int i = 0; i < 4000; i++) {
        double x = 10.0 + (double)i * 0.0005;
        ruta_mover(e.r, x, 40.0);
        ruta_linea(e.r, x + 0.0055, 40.0);
    }
    pintor_trazar(e.p, e.r);
    espera_alfa(e.l, 40, 40, 128, 2, "guiones_mixto: línea larga a duty 0.5");
    espera_alfa(e.l, 11, 40, 255, 1, "guiones_mixto: subcaminos cortos a duty 1.0");
    escena_libre(e);
}

static void prueba_remate_cuadrado_esquina(void) {
    // Diagonal a 45° con EXTREMO_CUADRADO, límite miter 1 y grosor 200:
    // la esquina proyectada sobresale sqrt(2)*100 ~= 141.4 px (> 100 px).
    Escena e = escena_u8(200, 200);
    pintor_extremo(e.p, EXTREMO_CUADRADO);
    pintor_limite_miter(e.p, 1.0);
    pintor_grosor(e.p, 200.0);
    ruta_mover(e.r, -400.0, -180.0);
    ruta_linea(e.r, -120.0, 100.0);
    pintor_trazar_rango(e.p, e.r, 0, 200);
    espera_alfa(e.l, 10, 100, 255, 0, "remate_cuadrado_esquina: diagonal X entra en lienzo");

    lienzo_borrar(e.l);
    ruta_reiniciar(e.r);
    ruta_mover(e.r, -180.0, -400.0);
    ruta_linea(e.r, 100.0, -120.0);
    pintor_trazar_rango(e.p, e.r, 0, 200);
    espera_alfa(e.l, 100, 10, 255, 0, "remate_cuadrado_esquina: diagonal Y no se recorta");
    escena_libre(e);
}

int main(void) {
    prueba_diag();
    prueba_nulos();
    prueba_rect_exacto();
    prueba_rect_parcial();
    prueba_rect_degenerado();
    prueba_poligono_plano();
    prueba_triangulos_pegados();
    prueba_recorte();
    prueba_pila_recorte();
    prueba_mascara_recorte();
    prueba_mascara_exacta();
    prueba_clip_ruta();
    prueba_clip_ruta_pila();
    prueba_triangulo();
    prueba_reglas_anidadas();
    prueba_devanados_opuestos();
    prueba_rects_alineados();
    prueba_circulo();
    prueba_uniones();
    prueba_extremos();
    prueba_extremo_punto();
    prueba_trazo_cerrado();
    prueba_escala_grosor();
    prueba_guiones();
    prueba_escala_guion();
    prueba_guion_subpixel();
    prueba_guion_fase_y_nulos();
    prueba_matrices();
    prueba_coordenadas_enormes();
    prueba_ruta_muchos_puntos();
    prueba_muchos_cerrar();
    prueba_curva_degenerada();
    prueba_curva_no_finita();
    prueba_color_y_opacidad();
    prueba_opaco();
    prueba_opaco_igual_que_mezcla();
    prueba_lienzo_float();
    prueba_paso();
    prueba_limpiar_zona();
    prueba_a_rgb();
    prueba_a_rgb_ancho();
    prueba_bandas();
    prueba_bandas_roseta();
    prueba_bandas_signos();
    prueba_bandas_camino_grande();
    prueba_memoria_reutilizada();
    prueba_bandas_trazo();
    prueba_union_enorme();
    prueba_guion_lejano();
    prueba_deforme();
    prueba_roseta_trazo_sin_franjas();
    prueba_puentes_subfilas();
    prueba_guion_impar_repetido();
    prueba_devanado_trazos();
    prueba_trazo_ida_y_vuelta();
    prueba_giro_180_sin_saliente();
    prueba_a_rgb_paralelo();
    prueba_vueltas_65536();
    prueba_guiones_empiezan();
    prueba_guiones_mixto();
    prueba_remate_cuadrado_esquina();
    if (fallos == 0) {
        printf("raster: %d comprobaciones, todo correcto\n", comprobaciones);
        return 0;
    }
    printf("raster: %d fallo(s) en %d comprobaciones\n", fallos, comprobaciones);
    return 1;
}
