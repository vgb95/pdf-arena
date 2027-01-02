// test_sombra.c: pruebas del módulo de sombreados con funciones y mallas
// analíticas de resultado conocido (gradientes lineales, retículas regulares y
// parches planos). Devuelve 0 si todo pasa.
#include "sombra.h"

// El módulo ve el lienzo como su vista mínima; las pruebas usan el nombre corto.
typedef LienzoSombra Lienzo;

static int fallos;

#define COMPROBAR(cond, ...)                     \
    do {                                         \
        if (!(cond)) {                           \
            fallos++;                            \
            printf("FALLO linea %d: ", __LINE__); \
            printf(__VA_ARGS__);                 \
            printf("\n");                        \
        }                                        \
    } while (0)

// ---------------------------------------------------------------- lienzo

static Lienzo *lienzo_nuevo(int ancho, int alto, int canales) {
    Lienzo *l = a_calloc(1, sizeof *l);
    if (!l) return NULL;
    l->ancho = ancho;
    l->alto = alto;
    l->canales = canales;
    l->datos = a_calloc((size_t)ancho * (size_t)alto * (size_t)canales, 1);
    if (!l->datos) {
        free(l);
        return NULL;
    }
    return l;
}

static void lienzo_libre(Lienzo *l) {
    if (!l) return;
    free(l->datos);
    free(l);
}

static void pixel(const Lienzo *l, int x, int y, int *r, int *g, int *b) {
    const unsigned char *p =
        l->datos + ((size_t)y * (size_t)l->ancho + (size_t)x) * (size_t)l->canales;
    if (l->canales == 1) {
        *r = *g = *b = p[0];
    } else {
        *r = p[0];
        *g = p[1];
        *b = p[2];
    }
}

static void comprobar_pixel(const Lienzo *l, int x, int y, int r, int g, int b, int tol) {
    int pr, pg, pb;
    pixel(l, x, y, &pr, &pg, &pb);
    COMPROBAR(abs(pr - r) <= tol && abs(pg - g) <= tol && abs(pb - b) <= tol,
              "pixel (%d,%d) = (%d,%d,%d), se esperaba (%d,%d,%d) +-%d",
              x, y, pr, pg, pb, r, g, b, tol);
}

// ---------------------------------------------------------------- funciones

// Tipo 1: (x, y) -> (x/100, y/100, 0.5), pensada para el dominio [0 100 0 100].
static void fn_cuadrado(void *ctx, const double *in, double *out) {
    (void)ctx;
    out[0] = in[0] / 100.0;
    out[1] = in[1] / 100.0;
    out[2] = 0.5;
}

// Tipo 1 sobre el dominio unitario: (x, y) -> (x, y, 0.5).
static void fn_unitario(void *ctx, const double *in, double *out) {
    (void)ctx;
    out[0] = in[0];
    out[1] = in[1];
    out[2] = 0.5;
}

// Casi plana: la variación en una celda de 16 px queda por debajo de la tolerancia.
static void fn_suave(void *ctx, const double *in, double *out) {
    (void)ctx;
    out[0] = 0.5 + in[0] * 0.00005;
    out[1] = 0.5 + in[1] * 0.00005;
    out[2] = 0.25;
}

// Tipos 2 y 3: t -> (t, 0, 1 - t).
static void fn_rampa(void *ctx, const double *in, double *out) {
    (void)ctx;
    out[0] = in[0];
    out[1] = 0.0;
    out[2] = 1.0 - in[0];
}

// Un componente (gris).
static void fn_gris(void *ctx, const double *in, double *out) {
    (void)ctx;
    out[0] = in[0];
}

// Cuatro componentes CMYK constantes.
static void fn_cmyk(void *ctx, const double *in, double *out) {
    (void)ctx;
    (void)in;
    out[0] = 0.0;
    out[1] = 1.0;
    out[2] = 1.0;
    out[3] = 0.0;
}

// ---------------------------------------------------------------- flujo de bits

typedef struct {
    unsigned char datos[8192];
    size_t bits;
} FlujoBits;

static void flujo_init(FlujoBits *f) {
    memset(f, 0, sizeof *f);
}

static void flujo_bits(FlujoBits *f, unsigned valor, int n) {
    for (int i = n - 1; i >= 0; i--) {
        if ((valor >> i) & 1u)
            f->datos[f->bits / 8] |= (unsigned char)(0x80u >> (f->bits % 8));
        f->bits++;
    }
}

static size_t flujo_bytes(const FlujoBits *f) {
    return (f->bits + 7) / 8;
}

// ---------------------------------------------------------------- tipo 1

static void prueba_tipo1(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_FUNCION;
    def.dominio[0] = 0;
    def.dominio[1] = 100;
    def.dominio[2] = 0;
    def.dominio[3] = 100;
    def.ncomp = 3;
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100},
                                fn_cuadrado, NULL);
    COMPROBAR(est == A_OK, "tipo 1 devolvió %d", (int)est);
    comprobar_pixel(l, 0, 0, 1, 1, 128, 2);
    comprobar_pixel(l, 50, 50, 129, 129, 128, 2);
    comprobar_pixel(l, 99, 99, 253, 253, 128, 2);
    lienzo_libre(l);
}

static void prueba_tipo1_dominio(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    memset(l->datos, 7, (size_t)100 * 100 * 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_FUNCION;
    def.dominio[0] = 30;
    def.dominio[1] = 70;
    def.dominio[2] = 30;
    def.dominio[3] = 70;
    def.ncomp = 3;
    sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, fn_cuadrado, NULL);
    comprobar_pixel(l, 10, 10, 7, 7, 7, 0);  // fuera del dominio: intacto
    comprobar_pixel(l, 50, 50, 129, 129, 128, 3);
    lienzo_libre(l);
}

static void prueba_tipo1_matriz(void) {
    Lienzo *l = lienzo_nuevo(200, 200, 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_FUNCION;
    def.dominio[0] = 0;
    def.dominio[1] = 1;
    def.dominio[2] = 0;
    def.dominio[3] = 1;
    def.ncomp = 3;
    Matriz m = {200, 0, 0, 200, 0, 0};
    sombra_dibujar(l, &def, m, (Rect){0, 0, 200, 200}, fn_unitario, NULL);
    comprobar_pixel(l, 0, 0, 1, 1, 128, 2);
    comprobar_pixel(l, 100, 100, 128, 128, 128, 2);
    comprobar_pixel(l, 199, 199, 255, 255, 128, 2);
    lienzo_libre(l);
}

static void prueba_tipo1_rotacion(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_FUNCION;
    def.dominio[0] = 0;
    def.dominio[1] = 100;
    def.dominio[2] = 0;
    def.dominio[3] = 100;
    def.ncomp = 3;
    // Gira 90 grados: el punto del sombreado (x, y) va a (100 - y, x).
    Matriz m = {0, 1, -1, 0, 100, 0};
    sombra_dibujar(l, &def, m, (Rect){0, 0, 100, 100}, fn_cuadrado, NULL);
    // El píxel (50, 10) viene de (10.5, 49.5): color (0.105, 0.495, 0.5).
    comprobar_pixel(l, 50, 10, 27, 126, 128, 2);
    lienzo_libre(l);
}

static void prueba_tipo1_suave(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_FUNCION;
    def.dominio[0] = 0;
    def.dominio[1] = 100;
    def.dominio[2] = 0;
    def.dominio[3] = 100;
    def.ncomp = 3;
    sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, fn_suave, NULL);
    // La interpolación bilineal de una función lineal es exacta.
    for (int k = 0; k < 100; k += 7) {
        double esperado = 0.5 + (k + 0.5) * 0.00005;
        int r = (int)(esperado * 255.0 + 0.5);
        comprobar_pixel(l, k, k, r, r, 64, 1);
    }
    lienzo_libre(l);
}

// ---------------------------------------------------------------- tipos 2 y 3

static void prueba_tipo2(void) {
    Lienzo *l = lienzo_nuevo(120, 10, 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[0] = 0;
    def.coords[1] = 0;
    def.coords[2] = 100;
    def.coords[3] = 0;
    def.extender[0] = 1;
    def.extender[1] = 1;
    def.ncomp = 3;
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 120, 10},
                                fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo 2 devolvió %d", (int)est);
    comprobar_pixel(l, 0, 0, 1, 0, 254, 1);    // t = 0.005
    comprobar_pixel(l, 50, 0, 129, 0, 126, 1); // t = 0.505
    comprobar_pixel(l, 110, 0, 255, 0, 0, 0);  // t > 1 con /Extend: t = 1
    lienzo_libre(l);
}

static void prueba_tipo2_sin_extender(void) {
    Lienzo *l = lienzo_nuevo(120, 10, 3);
    memset(l->datos, 9, (size_t)120 * 10 * 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[2] = 100;
    def.ncomp = 3;
    sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 120, 10}, fn_rampa, NULL);
    comprobar_pixel(l, 110, 5, 9, 9, 9, 0);  // más allá del final: intacto
    comprobar_pixel(l, 50, 5, 129, 0, 126, 1);
    lienzo_libre(l);
}

static void prueba_tipo3(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_RADIAL;
    def.coords[0] = 50;
    def.coords[1] = 50;
    def.coords[2] = 0;
    def.coords[3] = 50;
    def.coords[4] = 50;
    def.coords[5] = 50;
    def.extender[0] = 1;
    def.extender[1] = 1;
    def.ncomp = 3;
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100},
                                fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo 3 devolvió %d", (int)est);
    comprobar_pixel(l, 50, 50, 4, 0, 251, 1);   // radio 0.707: t = 0.0141
    comprobar_pixel(l, 99, 50, 252, 0, 3, 1);   // radio 49.5: t = 0.99
    comprobar_pixel(l, 0, 0, 255, 0, 0, 0);     // fuera con /Extend: t = 1
    lienzo_libre(l);
}

static void prueba_tipo3_sin_extender(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    memset(l->datos, 9, (size_t)100 * 100 * 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_RADIAL;
    def.coords[0] = 50;
    def.coords[1] = 50;
    def.coords[2] = 0;
    def.coords[3] = 50;
    def.coords[4] = 50;
    def.coords[5] = 50;
    def.ncomp = 3;
    sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, fn_rampa, NULL);
    comprobar_pixel(l, 0, 0, 9, 9, 9, 0);
    comprobar_pixel(l, 50, 50, 4, 0, 251, 1);
    lienzo_libre(l);
}

// ---------------------------------------------------------------- tipo 5

static void prueba_tipo5(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    flujo_init(&f);
    for (int j = 0; j < 3; j++) {
        for (int i = 0; i < 3; i++) {
            flujo_bits(&f, (unsigned)(i * 50), 8);   // x
            flujo_bits(&f, (unsigned)(j * 50), 8);   // y
            flujo_bits(&f, (unsigned)(i * 127), 8);  // r
            flujo_bits(&f, (unsigned)(j * 127), 8);  // g
            flujo_bits(&f, 0, 8);                    // b
        }
    }
    SombraDef def = {0};
    def.tipo = SOMBRA_MALLA_RETICULA;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.columnas = 3;
    def.alinear_filas = 1;
    const double dec[10] = {0, 255, 0, 255, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo 5 devolvió %d", (int)est);
    // (25, 5) cae en el primer triángulo del primer cuadro: lam = (0.38, 0.11, 0.51).
    comprobar_pixel(l, 25, 5, 65, 14, 0, 2);
    // (25, 45) cae en el segundo: lam = (0.09, 0.49, 0.42) sobre (127, 127, 0).
    comprobar_pixel(l, 25, 45, 65, 116, 0, 3);
    lienzo_libre(l);
}

static void prueba_tipo5_16(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    flujo_init(&f);
    // Retícula 2x2 en (0,0), (1,0), (0,1), (1,1) con /Decode [0 1 0 1 ...].
    for (int j = 0; j < 2; j++) {
        for (int i = 0; i < 2; i++) {
            flujo_bits(&f, i ? 65535u : 0u, 16);  // x
            flujo_bits(&f, j ? 65535u : 0u, 16);  // y
            flujo_bits(&f, (unsigned)(i * 255), 8);
            flujo_bits(&f, (unsigned)(j * 255), 8);
            flujo_bits(&f, 0, 8);
        }
    }
    SombraDef def = {0};
    def.tipo = SOMBRA_MALLA_RETICULA;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 16;
    def.bits_comp = 8;
    def.columnas = 2;
    def.alinear_filas = 1;
    const double dec[10] = {0, 1, 0, 1, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    Matriz m = {100, 0, 0, 100, 0, 0};
    AEstado est = sombra_dibujar(l, &def, m, (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo 5 de 16 bits devolvió %d", (int)est);
    // El campo de color es lineal (r = x, g = y): (80, 80) -> (205, 205, 0).
    comprobar_pixel(l, 80, 80, 205, 205, 0, 2);
    lienzo_libre(l);
}

// /VerticesPerRow desmedido o incoherente con el flujo: se rechaza antes de
// reservar las dos filas (con el valor de abajo serían decenas de GB).
static void prueba_tipo5_columnas_absurda(void) {
    Lienzo *l = lienzo_nuevo(20, 20, 3);
    memset(l->datos, 7, (size_t)20 * 20 * 3);
    FlujoBits f;
    flujo_init(&f);
    // Dos filas de dos vértices: el flujo es válido, el número de columnas no.
    for (int j = 0; j < 2; j++) {
        for (int i = 0; i < 2; i++) {
            flujo_bits(&f, (unsigned)(i * 255), 8);  // x
            flujo_bits(&f, (unsigned)(j * 255), 8);  // y
            flujo_bits(&f, 128, 8);                  // r
            flujo_bits(&f, 128, 8);                  // g
            flujo_bits(&f, 128, 8);                  // b
        }
    }
    SombraDef def = {0};
    def.tipo = SOMBRA_MALLA_RETICULA;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.alinear_filas = 1;
    const double dec[10] = {0, 255, 0, 255, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    // Muy por encima del tope: ni se intenta la reserva.
    def.columnas = 1 << 30;
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 20, 20}, NULL, NULL);
    COMPROBAR(est == A_ERR_LIMITE, "tipo 5 con columnas desmedidas devolvió %d", (int)est);
    // Dentro del tope pero imposible con este flujo: una fila no cabe en los datos.
    def.columnas = 100;
    est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 20, 20}, NULL, NULL);
    COMPROBAR(est == A_ERR_FORMATO, "tipo 5 con columnas incoherentes devolvió %d", (int)est);
    comprobar_pixel(l, 10, 10, 7, 7, 7, 0);  // el lienzo no se tocó
    lienzo_libre(l);
}

// ---------------------------------------------------------------- tipo 4

static void vertice4(FlujoBits *f, int flag, int x, int y, int r, int g, int b) {
    flujo_bits(f, (unsigned)flag, 2);
    flujo_bits(f, (unsigned)x, 8);
    flujo_bits(f, (unsigned)y, 8);
    flujo_bits(f, (unsigned)r, 8);
    flujo_bits(f, (unsigned)g, 8);
    flujo_bits(f, (unsigned)b, 8);
    flujo_bits(f, 0, 6);  // relleno al byte (ISO 32000-1 §8.7.4.5.5)
}

// Igual, con coordenadas de 16 bits para poder salir del lienzo.
static void vertice4_16(FlujoBits *f, unsigned x, unsigned y, int r, int g, int b) {
    flujo_bits(f, 0, 2);
    flujo_bits(f, x, 16);
    flujo_bits(f, y, 16);
    flujo_bits(f, (unsigned)r, 8);
    flujo_bits(f, (unsigned)g, 8);
    flujo_bits(f, (unsigned)b, 8);
    flujo_bits(f, 0, 6);  // relleno al byte (ISO 32000-1 §8.7.4.5.5)
}

static void prueba_tipo4(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    flujo_init(&f);
    vertice4(&f, 0, 0, 0, 255, 0, 0);
    vertice4(&f, 0, 100, 0, 0, 255, 0);
    vertice4(&f, 0, 0, 100, 0, 0, 255);
    vertice4(&f, 1, 100, 100, 255, 255, 0);  // flag 1: continúa la última arista
    SombraDef def = {0};
    def.tipo = SOMBRA_MALLA_LIBRE;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.bits_flag = 2;
    const double dec[10] = {0, 255, 0, 255, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo 4 devolvió %d", (int)est);
    // (10, 10) solo lo cubre el primer triángulo (v0, v1, v2): lam = (0.79, 0.105, 0.105).
    comprobar_pixel(l, 10, 10, 201, 27, 27, 3);
    // (80, 80) cae en el segundo, (v1, v2, v3) = (verde, azul, amarillo):
    // lam = (0.195, 0.195, 0.61) -> (0.61, 0.805, 0.195).
    comprobar_pixel(l, 80, 80, 156, 205, 50, 3);
    lienzo_libre(l);
}

static void prueba_tipo4_abanico(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    flujo_init(&f);
    vertice4(&f, 0, 0, 0, 255, 0, 0);
    vertice4(&f, 0, 100, 0, 0, 255, 0);
    vertice4(&f, 0, 0, 100, 0, 0, 255);
    vertice4(&f, 2, 100, 100, 255, 255, 0);  // flag 2: abanico desde el primer vértice
    SombraDef def = {0};
    def.tipo = SOMBRA_MALLA_LIBRE;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.bits_flag = 2;
    const double dec[10] = {0, 255, 0, 255, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo 4 en abanico devolvió %d", (int)est);
    // El segundo triángulo es (v0, v2, v3): en (30, 80), lam = (0.195, 0.5, 0.305).
    comprobar_pixel(l, 30, 80, 128, 78, 128, 2);
    // En (40, 80), lam = (0.195, 0.4, 0.405).
    comprobar_pixel(l, 40, 80, 153, 103, 102, 2);
    lienzo_libre(l);
}

static void prueba_pliegue(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    flujo_init(&f);
    vertice4(&f, 0, 0, 0, 255, 0, 0);
    vertice4(&f, 0, 100, 0, 0, 255, 0);
    vertice4(&f, 0, 0, 100, 0, 0, 255);
    // El mismo triángulo otra vez, amarillo: el último pintado debe ganar.
    vertice4(&f, 0, 0, 0, 255, 255, 0);
    vertice4(&f, 0, 100, 0, 255, 255, 0);
    vertice4(&f, 0, 0, 100, 255, 255, 0);
    SombraDef def = {0};
    def.tipo = SOMBRA_MALLA_LIBRE;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.bits_flag = 2;
    const double dec[10] = {0, 255, 0, 255, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    comprobar_pixel(l, 10, 10, 255, 255, 0, 1);
    lienzo_libre(l);
}

// ---------------------------------------------------------------- máscara de bloques

static unsigned char ref_byte(float v) {
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return (unsigned char)(v * 255.0f + 0.5f);
}

// Composición de un píxel tocado una sola vez: lo que guarda el búfer de peso
// (cob*rgb) y lo que compone malla_terminar con el fondo.
static void referencia_pixel(Lienzo *l, int x, int y, float cob, const float rgb[3]) {
    unsigned char *p =
        l->datos + ((size_t)y * (size_t)l->ancho + (size_t)x) * (size_t)l->canales;
    if (cob >= 1.0f) {
        if (l->canales == 1) {
            p[0] = ref_byte(0.299f * rgb[0] + 0.587f * rgb[1] + 0.114f * rgb[2]);
        } else {
            p[0] = ref_byte(rgb[0]);
            p[1] = ref_byte(rgb[1]);
            p[2] = ref_byte(rgb[2]);
        }
        return;
    }
    float fondo[3] = {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f};
    float r[3];
    for (int i = 0; i < 3; i++) {
        float guardado = cob * rgb[i];              // lo que deja malla_frag
        r[i] = guardado + (1.0f - cob) * fondo[i];  // lo que compone malla_terminar
    }
    if (l->canales == 1) {
        p[0] = ref_byte(0.299f * r[0] + 0.587f * r[1] + 0.114f * r[2]);
    } else {
        p[0] = ref_byte(r[0]);
        p[1] = ref_byte(r[1]);
        p[2] = ref_byte(r[2]);
    }
}

// Copia exacta del rasterizado píxel a píxel anterior a la máscara jerárquica
// (malla_triangulo sin bloques): comprueba que la máscara solo descarta trabajo
// y nunca cambia el resultado.
static void referencia_triangulo(Lienzo *l, Punto pa, Punto pb, Punto pc,
                                const float *ca, const float *cb, const float *cc,
                                int ncomp) {
    double ax = pa.x, ay = pa.y;
    double bx = pb.x, by = pb.y;
    double cx = pc.x, cy = pc.y;
    if (!isfinite(ax) || !isfinite(ay) || !isfinite(bx) || !isfinite(by) ||
        !isfinite(cx) || !isfinite(cy))
        return;
    double area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    if (!(fabs(area) > 1e-12)) return;
    if (area < 0.0) {
        double t;
        t = bx; bx = cx; cx = t;
        t = by; by = cy; cy = t;
        const float *tc = cb; cb = cc; cc = tc;
        area = -area;
    }
    double xmin = fmin(ax, fmin(bx, cx)), xmax = fmax(ax, fmax(bx, cx));
    double ymin = fmin(ay, fmin(by, cy)), ymax = fmax(ay, fmax(by, cy));
    if (!(xmin <= xmax) || !(ymin <= ymax)) return;
    if (xmin < -1.0) xmin = -1.0;
    if (xmax > (double)l->ancho + 1.0) xmax = (double)l->ancho + 1.0;
    if (ymin < -1.0) ymin = -1.0;
    if (ymax > (double)l->alto + 1.0) ymax = (double)l->alto + 1.0;
    int ix0 = (int)ceil(xmin) - 1, ix1 = (int)ceil(xmax) - 1;
    int iy0 = (int)ceil(ymin) - 1, iy1 = (int)ceil(ymax) - 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > l->ancho - 1) ix1 = l->ancho - 1;
    if (iy1 > l->alto - 1) iy1 = l->alto - 1;
    if (ix0 > ix1 || iy0 > iy1) return;
    double d0x = -(cy - by), d0y = cx - bx;
    double d1x = -(ay - cy), d1y = ax - cx;
    double d2x = -(by - ay), d2y = bx - ax;
    double u0 = 0.5 * (fabs(d0x) + fabs(d0y));
    double u1 = 0.5 * (fabs(d1x) + fabs(d1y));
    double u2 = 0.5 * (fabs(d2x) + fabs(d2y));
    double px = ix0 + 0.5, py = iy0 + 0.5;
    double f0 = (cx - bx) * (py - by) - (cy - by) * (px - bx);
    double f1 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
    double f2 = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
    double inv_area = 1.0 / area;
    int n = (l->ancho * l->alto <= (1 << 20)) ? 2 : 1;
    if (area >= 16.0 && n < 2) n = 2;
    if (area >= 256.0 && n < 4) n = 4;
    double paso_m = 1.0 / n;
    double comp[SOMBRA_MAX_COMP];
    float rgb[3];
    for (int y = iy0; y <= iy1; y++) {
        double r0 = f0, r1 = f1, r2 = f2;
        for (int x = ix0; x <= ix1; x++) {
            if (r0 >= -u0 && r1 >= -u1 && r2 >= -u2) {
                float cob;
                if (r0 >= u0 && r1 >= u1 && r2 >= u2) {
                    cob = 1.0f;
                } else if (n == 1) {
                    cob = (r0 >= 0.0 && r1 >= 0.0 && r2 >= 0.0) ? 1.0f : 0.0f;
                } else {
                    int dentro = 0;
                    for (int sy = 0; sy < n; sy++) {
                        double oy = (sy + 0.5) * paso_m - 0.5;
                        double e0 = r0 + oy * d0y, e1 = r1 + oy * d1y, e2 = r2 + oy * d2y;
                        for (int sx = 0; sx < n; sx++) {
                            double ox = (sx + 0.5) * paso_m - 0.5;
                            if (e0 + ox * d0x > 0.0 && e1 + ox * d1x > 0.0 &&
                                e2 + ox * d2x > 0.0)
                                dentro++;
                        }
                    }
                    cob = (float)dentro / (float)(n * n);
                }
                if (cob > 0.0f) {
                    double l0 = r0 * inv_area, l1 = r1 * inv_area, l2 = r2 * inv_area;
                    if (l0 < 0.0) l0 = 0.0;
                    if (l1 < 0.0) l1 = 0.0;
                    if (l2 < 0.0) l2 = 0.0;
                    double suma = l0 + l1 + l2;
                    if (suma > 0.0) {
                        l0 /= suma;
                        l1 /= suma;
                        l2 /= suma;
                    } else {
                        l0 = l1 = l2 = 1.0 / 3.0;
                    }
                    for (int k = 0; k < ncomp; k++)
                        comp[k] = l0 * ca[k] + l1 * cb[k] + l2 * cc[k];
                    // aplicar_color sin a_rgb y con tres componentes: recorta.
                    for (int k = 0; k < 3; k++) {
                        float v = (float)comp[k];
                        rgb[k] = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                    }
                    referencia_pixel(l, x, y, cob, rgb);
                }
            }
            r0 += d0x; r1 += d1x; r2 += d2x;
        }
        f0 += d0y; f1 += d1y; f2 += d2y;
    }
}

// Copia exacta del tramo interior de malla_triangulo anterior a la optimización
// S1: normalización por fila, valor en el borde izquierdo de la fila e
// incremento por x, con el recorte genérico por píxel. Solo pinta bloques
// cubiertos enteros: el triángulo de la prueba encierra el lienzo, así que lo
// son todos y se comparan los 90.000 píxeles.
static void referencia_interior(Lienzo *l, Punto pa, Punto pb, Punto pc,
                                const float *ca, const float *cb, const float *cc,
                                int ncomp) {
    double ax = pa.x, ay = pa.y;
    double bx = pb.x, by = pb.y;
    double cx = pc.x, cy = pc.y;
    double area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    if (!(fabs(area) > 1e-12)) return;
    if (area < 0.0) {
        double t;
        t = bx; bx = cx; cx = t;
        t = by; by = cy; cy = t;
        const float *tc = cb; cb = cc; cc = tc;
        area = -area;
    }
    double xmin = fmin(ax, fmin(bx, cx)), xmax = fmax(ax, fmax(bx, cx));
    double ymin = fmin(ay, fmin(by, cy)), ymax = fmax(ay, fmax(by, cy));
    if (xmin < -1.0) xmin = -1.0;
    if (xmax > (double)l->ancho + 1.0) xmax = (double)l->ancho + 1.0;
    if (ymin < -1.0) ymin = -1.0;
    if (ymax > (double)l->alto + 1.0) ymax = (double)l->alto + 1.0;
    int ix0 = (int)ceil(xmin) - 1, ix1 = (int)ceil(xmax) - 1;
    int iy0 = (int)ceil(ymin) - 1, iy1 = (int)ceil(ymax) - 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > l->ancho - 1) ix1 = l->ancho - 1;
    if (iy1 > l->alto - 1) iy1 = l->alto - 1;
    if (ix0 > ix1 || iy0 > iy1) return;
    double d0x = -(cy - by), d0y = cx - bx;
    double d1x = -(ay - cy), d1y = ax - cx;
    double d2x = -(by - ay), d2y = bx - ax;
    double u0 = 0.5 * (fabs(d0x) + fabs(d0y));
    double u1 = 0.5 * (fabs(d1x) + fabs(d1y));
    double u2 = 0.5 * (fabs(d2x) + fabs(d2y));
    double inv_area = 1.0 / area;
    double px = ix0 + 0.5, py = iy0 + 0.5;
    double f0 = (cx - bx) * (py - by) - (cy - by) * (px - bx);
    double f1 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
    double f2 = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
    double comp[SOMBRA_MAX_COMP];
    float rgb[3];
    for (int y = iy0; y <= iy1; y += 8) {  // BLOQUE = 8 en sombra.c
        int y1 = y + 7 > iy1 ? iy1 : y + 7;
        int alto = y1 - y + 1;
        for (int x = ix0; x <= ix1; x += 8) {
            int x1 = x + 7 > ix1 ? ix1 : x + 7;
            int ancho = x1 - x + 1;
            double ox = (double)(x - ix0), oy = (double)(y - iy0);
            double r0 = f0 + ox * d0x + oy * d0y;
            double r1 = f1 + ox * d1x + oy * d1y;
            double r2 = f2 + ox * d2x + oy * d2y;
            double ex0 = (ancho - 1) * d0x, ey0 = (alto - 1) * d0y;
            double ex1 = (ancho - 1) * d1x, ey1 = (alto - 1) * d1y;
            double ex2 = (ancho - 1) * d2x, ey2 = (alto - 1) * d2y;
            double min0 = r0 + fmin(0.0, ex0) + fmin(0.0, ey0);
            double min1 = r1 + fmin(0.0, ex1) + fmin(0.0, ey1);
            double min2 = r2 + fmin(0.0, ex2) + fmin(0.0, ey2);
            if (!(min0 >= u0 && min1 >= u1 && min2 >= u2)) continue;  // no interior
            double rr0 = r0, rr1 = r1, rr2 = r2;
            for (int j = 0; j < alto; j++) {
                double l0 = rr0 * inv_area;
                double l1 = rr1 * inv_area;
                double l2 = rr2 * inv_area;
                double suma = l0 + l1 + l2;
                double isuma = suma > 0.0 ? 1.0 / suma : 1.0;
                l0 *= isuma; l1 *= isuma; l2 *= isuma;
                double dc[SOMBRA_MAX_COMP];
                for (int k = 0; k < ncomp; k++) {
                    comp[k] = l0 * ca[k] + l1 * cb[k] + l2 * cc[k];
                    dc[k] = (d0x * ca[k] + d1x * cb[k] + d2x * cc[k]) * inv_area * isuma;
                }
                for (int i = 0; i < ancho; i++) {
                    for (int k = 0; k < 3; k++) {
                        float v = (float)comp[k];
                        rgb[k] = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                    }
                    referencia_pixel(l, x + i, y + j, 1.0f, rgb);
                    for (int k = 0; k < ncomp; k++) comp[k] += dc[k];
                }
                rr0 += d0y; rr1 += d1y; rr2 += d2y;
            }
        }
    }
}

// Dibuja un triángulo Gouraud suelto (tipo 4) con coordenadas y colores de 8 bits.
static void dibujar_triangulo(Lienzo *l, const double v[3][2], const int c[3][3]) {
    FlujoBits f;
    flujo_init(&f);
    for (int i = 0; i < 3; i++)
        vertice4(&f, 0, (int)v[i][0], (int)v[i][1], c[i][0], c[i][1], c[i][2]);
    SombraDef def = {0};
    def.tipo = SOMBRA_MALLA_LIBRE;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.bits_flag = 2;
    const double dec[10] = {0, 255, 0, 255, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, l->ancho, l->alto},
                                NULL, NULL);
    COMPROBAR(est == A_OK, "triángulo Gouraud: sombra_dibujar devolvió %d", (int)est);
}

// Cuenta los píxeles que difieren del lienzo de referencia en más de `tol`.
static void comparar_lienzos(const Lienzo *a, const Lienzo *b, int tol, const char *nombre) {
    int distintos = 0, peor = 0;
    for (int y = 0; y < a->alto; y++) {
        for (int x = 0; x < a->ancho; x++) {
            int ra, ga, ba, rb, gb, bb;
            pixel(a, x, y, &ra, &ga, &ba);
            pixel(b, x, y, &rb, &gb, &bb);
            int d = abs(ra - rb);
            if (abs(ga - gb) > d) d = abs(ga - gb);
            if (abs(ba - bb) > d) d = abs(ba - bb);
            if (d > tol) {
                distintos++;
                if (d > peor) peor = d;
            }
        }
    }
    COMPROBAR(distintos == 0,
              "%s: %d píxeles fuera de tolerancia, el peor con diferencia %d (+-%d)",
              nombre, distintos, peor, tol);
}

static void prueba_mascara(void) {
    Lienzo *nuevo = lienzo_nuevo(300, 300, 3);
    Lienzo *viejo = lienzo_nuevo(300, 300, 3);
    COMPROBAR(nuevo != NULL && viejo != NULL, "sin memoria para los lienzos");
    if (!nuevo || !viejo) {
        lienzo_libre(nuevo);
        lienzo_libre(viejo);
        return;
    }
    // Triángulo grande e inclinado: cruza bloques interiores, de borde y vacíos.
    static const double vertices[3][2] = {{10, 20}, {250, 40}, {60, 240}};
    static const int colores[3][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}};
    dibujar_triangulo(nuevo, vertices, colores);
    // La referencia ve los vértices como los decodifica el lector (enteros
    // exactos) y cada componente de color ya dividida por 255.
    Punto p[3];
    float c[3][3];
    for (int i = 0; i < 3; i++) {
        p[i] = (Punto){vertices[i][0], vertices[i][1]};
        for (int k = 0; k < 3; k++) c[i][k] = (float)((double)colores[i][k] / 255.0);
    }
    referencia_triangulo(viejo, p[0], p[1], p[2], c[0], c[1], c[2], 3);
    comparar_lienzos(nuevo, viejo, 1, "triángulo grande");

    // Segundo caso con aritmética exacta (catetos de 128 px, área potencia de
    // dos y colores primarios): la máscara no puede cambiar ni un nivel.
    memset(nuevo->datos, 0, (size_t)nuevo->ancho * (size_t)nuevo->alto * (size_t)nuevo->canales);
    memset(viejo->datos, 0, (size_t)viejo->ancho * (size_t)viejo->alto * (size_t)viejo->canales);
    static const double vertices2[3][2] = {{0, 0}, {128, 0}, {0, 128}};
    static const int colores2[3][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}};
    dibujar_triangulo(nuevo, vertices2, colores2);
    for (int i = 0; i < 3; i++) {
        p[i] = (Punto){vertices2[i][0], vertices2[i][1]};
        for (int k = 0; k < 3; k++) c[i][k] = (float)((double)colores2[i][k] / 255.0);
    }
    referencia_triangulo(viejo, p[0], p[1], p[2], c[0], c[1], c[2], 3);
    comparar_lienzos(nuevo, viejo, 0, "triángulo exacto");

    lienzo_libre(nuevo);
    lienzo_libre(viejo);
}

// El tramo interior (bloques cubiertos enteros) calcula el color por filas:
// valor en el borde izquierdo e incremento por x. Se compara contra la copia
// exacta del cálculo anterior sobre los 90.000 píxeles de un lienzo 300x300
// que un triángulo enorme cubre entero, con tolerancia 1.
static void prueba_interior(void) {
    Lienzo *nuevo = lienzo_nuevo(300, 300, 3);
    Lienzo *viejo = lienzo_nuevo(300, 300, 3);
    COMPROBAR(nuevo != NULL && viejo != NULL, "sin memoria para los lienzos");
    if (!nuevo || !viejo) {
        lienzo_libre(nuevo);
        lienzo_libre(viejo);
        return;
    }
    FlujoBits f;
    flujo_init(&f);
    static const unsigned vertices[3][2] = {{0, 0}, {65535, 0}, {0, 65535}};
    static const int colores[3][3] = {{255, 0, 0}, {128, 0, 255}, {0, 255, 128}};
    for (int i = 0; i < 3; i++)
        vertice4_16(&f, vertices[i][0], vertices[i][1],
                    colores[i][0], colores[i][1], colores[i][2]);
    SombraDef def = {0};
    def.tipo = SOMBRA_MALLA_LIBRE;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 16;
    def.bits_comp = 8;
    def.bits_flag = 2;
    // Coordenadas de -1000 a 4000 (el triángulo encierra el lienzo). El color
    // va de -1 a 3 en rojo (recorta por arriba) y de -1 a 1 en verde y azul
    // (recortan por abajo): se prueban los dos extremos del recorte.
    const double dec[10] = {-1000, 4000, -1000, 4000, -1, 3, -1, 1, -1, 1};
    memcpy(def.decode, dec, sizeof dec);
    AEstado est = sombra_dibujar(nuevo, &def, matriz_identidad(), (Rect){0, 0, 300, 300},
                                NULL, NULL);
    COMPROBAR(est == A_OK, "triángulo interior: sombra_dibujar devolvió %d", (int)est);
    // Los vértices tal como los decodifica el lector y cada componente de color
    // como float, igual que en leer_vertice.
    Punto p[3] = {{-1000, -1000}, {4000, -1000}, {-1000, 4000}};
    float c[3][3];
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 3; k++)
            c[i][k] = (float)(dec[4 + 2 * k] +
                              (double)colores[i][k] * (dec[5 + 2 * k] - dec[4 + 2 * k]) / 255.0);
    referencia_interior(viejo, p[0], p[1], p[2], c[0], c[1], c[2], 3);
    comparar_lienzos(nuevo, viejo, 1, "triángulo interior");
    lienzo_libre(nuevo);
    lienzo_libre(viejo);
}

// Un triángulo de color constante deja bordes de cobertura parcial. El borde
// debe quedar premultiplicado con el alfa de su cobertura, no opaco, y visto
// sobre blanco con el color de la mezcla con el fondo, no a oscuras.
static void prueba_borde_cobertura(void) {
    Lienzo *transparente = lienzo_nuevo(100, 100, 4);
    Lienzo *blanco = lienzo_nuevo(100, 100, 4);
    COMPROBAR(transparente != NULL && blanco != NULL, "sin memoria para los lienzos");
    if (!transparente || !blanco) {
        lienzo_libre(transparente);
        lienzo_libre(blanco);
        return;
    }
    memset(blanco->datos, 255, (size_t)100 * 100 * 4);  // blanco opaco
    static const double vertices[3][2] = {{10, 10}, {90, 10}, {10, 90}};
    static const int rojo[3][3] = {{255, 0, 0}, {255, 0, 0}, {255, 0, 0}};
    dibujar_triangulo(transparente, vertices, rojo);
    dibujar_triangulo(blanco, vertices, rojo);

    int parciales = 0;
    for (int y = 0; y < 100; y++) {
        for (int x = 0; x < 100; x++) {
            const unsigned char *pt = transparente->datos + ((size_t)y * 100 + x) * 4;
            const unsigned char *pb = blanco->datos + ((size_t)y * 100 + x) * 4;
            if (pt[3] == 0) {
                COMPROBAR(pt[0] == 0 && pt[1] == 0 && pt[2] == 0,
                          "(%d,%d): píxel sin cobertura tocado", x, y);
                continue;
            }
            // Premultiplicado: con rojo, el canal rojo es el alfa y los demás
            // cero. Con el alfa forzado a 255 el borde saldría a oscuras.
            COMPROBAR(pt[0] == pt[3] && pt[1] == 0 && pt[2] == 0,
                      "(%d,%d): borde no premultiplicado (%d,%d,%d), alfa %d",
                      x, y, pt[0], pt[1], pt[2], pt[3]);
            // Sobre blanco: la mezcla con el fondo, no el rojo a oscuras.
            int mezcla = 255 - pt[3];
            COMPROBAR(abs(pb[0] - 255) <= 1 && abs(pb[1] - mezcla) <= 1 &&
                          abs(pb[2] - mezcla) <= 1,
                      "(%d,%d): sobre blanco (%d,%d,%d), se esperaba (%d,%d,%d)",
                      x, y, pb[0], pb[1], pb[2], 255, mezcla, mezcla);
            if (pt[3] < 255) parciales++;
        }
    }
    COMPROBAR(parciales > 0, "el triángulo no dejó borde con cobertura parcial");
    lienzo_libre(transparente);
    lienzo_libre(blanco);
}

// ---------------------------------------------------------------- tipos 6 y 7

// Escribe un parche en el formato de ISO 32000-1 §8.7.4.5.7-8: un flag, los
// nvert puntos (x, y) y los 4 colores de esquina c00, c01, c11, c10.
static void parche(FlujoBits *f, int flag, int nvert, const double (*pts)[2]) {
    flujo_bits(f, (unsigned)flag, 2);
    for (int i = 0; i < nvert; i++) {
        flujo_bits(f, (unsigned)(pts[i][0] / 100.0 * 255.0 + 0.5), 8);
        flujo_bits(f, (unsigned)(pts[i][1] / 100.0 * 255.0 + 0.5), 8);
    }
    static const unsigned col[4][3] = {
        {0, 0, 128}, {0, 255, 128}, {255, 255, 128}, {255, 0, 128},
    };
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 3; k++) flujo_bits(f, col[i][k], 8);
}

static void prueba_tipo6(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    flujo_init(&f);
    // Cuadrado de 100x100 con los 12 puntos de borde en orden ISO: el color se
    // interpola de las esquinas (c00, c10, c01, c11).
    const double pts[12][2] = {
        {0, 0},           {0, 100.0 / 3}, {0, 200.0 / 3}, {0, 100},
        {100.0 / 3, 100}, {200.0 / 3, 100}, {100, 100},
        {100, 200.0 / 3}, {100, 100.0 / 3}, {100, 0},
        {200.0 / 3, 0},   {100.0 / 3, 0},
    };
    parche(&f, 0, 12, pts);
    SombraDef def = {0};
    def.tipo = SOMBRA_PARCHE_COONS;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.bits_flag = 2;
    def.vertices_parche = 12;
    const double dec[10] = {0, 100, 0, 100, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo 6 devolvió %d", (int)est);
    comprobar_pixel(l, 25, 75, 65, 193, 128, 3);
    comprobar_pixel(l, 50, 50, 129, 129, 128, 3);
    lienzo_libre(l);
}

static void prueba_tipo7(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    flujo_init(&f);
    // Los 12 puntos de borde del cuadrado más los 4 internos, en orden ISO.
    const double pts[16][2] = {
        {0, 0},           {0, 100.0 / 3},   {0, 200.0 / 3},   {0, 100},
        {100.0 / 3, 100}, {200.0 / 3, 100}, {100, 100},
        {100, 200.0 / 3}, {100, 100.0 / 3}, {100, 0},
        {200.0 / 3, 0},   {100.0 / 3, 0},
        {100.0 / 3, 100.0 / 3}, {100.0 / 3, 200.0 / 3},
        {200.0 / 3, 200.0 / 3}, {200.0 / 3, 100.0 / 3},
    };
    parche(&f, 0, 16, pts);
    SombraDef def = {0};
    def.tipo = SOMBRA_PARCHE_TENSOR;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.bits_flag = 2;
    def.vertices_parche = 16;
    const double dec[10] = {0, 100, 0, 100, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo 7 devolvió %d", (int)est);
    comprobar_pixel(l, 25, 75, 65, 193, 128, 3);
    comprobar_pixel(l, 50, 50, 129, 129, 128, 3);
    lienzo_libre(l);
}

// ---------------------------------------------------------------- color y lienzo

static void prueba_color(void) {
    const double gris[1] = {0.5};
    const double cmyk[4] = {0, 1, 1, 0};
    const double dos[2] = {0.25, 0.75};
    float rgb[3];
    sombra_color_estandar((void *)(intptr_t)1, gris, rgb);
    COMPROBAR(fabsf(rgb[0] - 0.5f) < 1e-6f && fabsf(rgb[1] - 0.5f) < 1e-6f &&
                  fabsf(rgb[2] - 0.5f) < 1e-6f,
              "gris = %f %f %f", (double)rgb[0], (double)rgb[1], (double)rgb[2]);
    sombra_color_estandar((void *)(intptr_t)4, cmyk, rgb);
    COMPROBAR(fabsf(rgb[0] - 0.929f) < 1e-6f && fabsf(rgb[1] - 0.110f) < 1e-6f &&
                  fabsf(rgb[2] - 0.141f) < 1e-6f,
              "cmyk = %f %f %f", (double)rgb[0], (double)rgb[1], (double)rgb[2]);
    sombra_color_estandar((void *)(intptr_t)2, dos, rgb);
    COMPROBAR(fabsf(rgb[0] - 0.25f) < 1e-6f && fabsf(rgb[1] - 0.75f) < 1e-6f &&
                  fabsf(rgb[2]) < 1e-6f,
              "dos = %f %f %f", (double)rgb[0], (double)rgb[1], (double)rgb[2]);
}

static void prueba_cmyk(void) {
    Lienzo *l = lienzo_nuevo(10, 10, 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[2] = 10;
    def.extender[0] = 1;
    def.extender[1] = 1;
    def.ncomp = 4;
    def.a_rgb = sombra_color_estandar;
    def.ctx_color = (void *)(intptr_t)4;
    sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 10, 10}, fn_cmyk, NULL);
    comprobar_pixel(l, 5, 5, 237, 28, 36, 0);
    lienzo_libre(l);
}

static void prueba_gris(void) {
    Lienzo *l = lienzo_nuevo(20, 4, 1);
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[2] = 20;
    def.extender[1] = 1;
    def.ncomp = 1;
    sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 20, 4}, fn_gris, NULL);
    int r, g, b;
    pixel(l, 10, 1, &r, &g, &b);
    COMPROBAR(abs(r - 134) <= 1, "gris = %d", r);  // t = 10.5/20 = 0.525
    lienzo_libre(l);
}

static void prueba_rgba(void) {
    Lienzo *l = lienzo_nuevo(4, 4, 4);
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[2] = 4;
    def.ncomp = 3;
    sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 4, 4}, fn_rampa, NULL);
    COMPROBAR(l->datos[3] == 255, "alfa = %d", l->datos[3]);
    lienzo_libre(l);
}

static void prueba_recorte(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    memset(l->datos, 5, (size_t)100 * 100 * 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[2] = 100;
    def.extender[0] = 1;
    def.extender[1] = 1;
    def.ncomp = 3;
    sombra_dibujar(l, &def, matriz_identidad(), (Rect){10, 10, 20, 20}, fn_rampa, NULL);
    comprobar_pixel(l, 5, 5, 5, 5, 5, 0);
    comprobar_pixel(l, 25, 25, 5, 5, 5, 0);
    int r, g, b;
    pixel(l, 15, 15, &r, &g, &b);
    COMPROBAR(r != 5 || g != 5 || b != 5, "el recorte no pintó nada");
    lienzo_libre(l);
}

// ---------------------------------------------------------------- API

static void prueba_preparado(void) {
    Lienzo *l = lienzo_nuevo(50, 50, 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[2] = 50;
    def.extender[0] = 1;
    def.extender[1] = 1;
    def.ncomp = 3;
    Sombra *s = sombra_preparar(&def);
    COMPROBAR(s != NULL, "sombra_preparar devolvió NULL");
    COMPROBAR(sombra_pintar(l, s, matriz_identidad(), (Rect){0, 0, 50, 50}, fn_rampa, NULL) == A_OK,
              "sombra_pintar falló");
    sombra_destruir(s);
    comprobar_pixel(l, 25, 25, 130, 0, 125, 1);  // t = 0.51
    lienzo_libre(l);
}

static void prueba_errores(void) {
    Lienzo *l = lienzo_nuevo(10, 10, 3);
    COMPROBAR(sombra_dibujar(l, NULL, matriz_identidad(), (Rect){0, 0, 10, 10}, fn_rampa, NULL) ==
                  A_ERR_FORMATO,
              "debería fallar sin definición");
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.ncomp = 3;
    COMPROBAR(sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 10, 10}, NULL, NULL) ==
                  A_ERR_FORMATO,
              "debería fallar sin función");
    def.tipo = SOMBRA_MALLA_RETICULA;
    COMPROBAR(sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 10, 10}, NULL, NULL) ==
                  A_ERR_FORMATO,
              "debería fallar sin datos");
    // Matriz singular: no pinta y no falla.
    def.tipo = SOMBRA_AXIAL;
    Matriz singular = {0, 0, 0, 0, 0, 0};
    COMPROBAR(sombra_dibujar(l, &def, singular, (Rect){0, 0, 10, 10}, fn_rampa, NULL) == A_OK,
              "una matriz singular no debería ser un error");
    lienzo_libre(l);
}

static void fn_dom_2_6(void *ctx, const double *in, double *out) {
    (void)ctx;
    double u = (in[0] - 2.0) / 4.0;
    if (u < 0.0) u = 0.0;
    if (u > 1.0) u = 1.0;
    out[0] = u;
    out[1] = 1.0 - u;
    out[2] = 0.0;
}

static void prueba_dominio_y_fondo(void) {
    // Tipo 2 con /Domain [2, 6] y /Background azul sin /Extend.
    Lienzo *l = lienzo_nuevo(100, 20, 4);
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.dominio[0] = 2.0;
    def.dominio[1] = 6.0;
    def.coords[0] = 20.0;
    def.coords[2] = 80.0;
    def.ncomp = 3;
    def.hay_fondo = 1;
    def.fondo[0] = 0.0f;
    def.fondo[1] = 0.0f;
    def.fondo[2] = 1.0f;
    COMPROBAR(sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 20},
                             fn_dom_2_6, NULL) == A_OK,
              "dominio/fondo tipo 2 falló");
    comprobar_pixel(l, 5, 10, 0, 0, 255, 0);      // fuera de Extend -> /Background
    comprobar_pixel(l, 95, 10, 0, 0, 255, 0);     // fuera de Extend -> /Background
    comprobar_pixel(l, 50, 10, 129, 126, 0, 2);   // t ~ 0.5 -> u ~ 4.0 -> (0.5, 0.5, 0)
    lienzo_libre(l);

    // Tipo 3 con /Domain [2, 6] y /Background verde sin /Extend.
    Lienzo *l3 = lienzo_nuevo(100, 100, 4);
    SombraDef d3 = {0};
    d3.tipo = SOMBRA_RADIAL;
    d3.dominio[0] = 2.0;
    d3.dominio[1] = 6.0;
    d3.coords[0] = 50.0;
    d3.coords[1] = 50.0;
    d3.coords[2] = 10.0;
    d3.coords[3] = 50.0;
    d3.coords[4] = 50.0;
    d3.coords[5] = 40.0;
    d3.ncomp = 3;
    d3.hay_fondo = 1;
    d3.fondo[1] = 1.0f;
    COMPROBAR(sombra_dibujar(l3, &d3, matriz_identidad(), (Rect){0, 0, 100, 100},
                             fn_dom_2_6, NULL) == A_OK,
              "dominio/fondo tipo 3 falló");
    comprobar_pixel(l3, 5, 5, 0, 255, 0, 0);      // fuera -> /Background
    comprobar_pixel(l3, 50, 50, 0, 255, 0, 0);    // r < r0 -> /Background
    comprobar_pixel(l3, 75, 50, 129, 126, 0, 4);  // r ~ 25.5 -> t ~ 0.5 -> u ~ 4.0
    lienzo_libre(l3);
}

typedef struct {
    double ult_x, ult_y;
    int visto;
} RecogeCoord;

static void fn_recoge_coord(void *ctx, const double *in, double *out) {
    RecogeCoord *rc = (RecogeCoord *)ctx;
    rc->ult_x = in[0];
    rc->ult_y = in[1];
    rc->visto = 1;
    out[0] = 0.5;
    out[1] = 0.5;
    out[2] = 0.5;
}

static void fn_recoge_lote(void *ctx, const double *in, double *out, int n) {
    RecogeCoord *rc = (RecogeCoord *)ctx;
    for (int i = 0; i < n; i++) {
        rc->ult_x = in[2 * i];
        rc->ult_y = in[2 * i + 1];
        rc->visto = 1;
        out[3 * i + 0] = 0.5;
        out[3 * i + 1] = 0.5;
        out[3 * i + 2] = 0.5;
    }
}

// Onda cuadrada de periodo 1 píxel en X (0 en la mitad izquierda, 1 en la
// derecha) y rampa en Y para evitar la interpolación bilineal de celda.
static void fn_alta_frec_ss(void *ctx, const double *in, double *out) {
    (void)ctx;
    double fx = in[0] - floor(in[0]);
    out[0] = fx < 0.5 ? 0.0 : 1.0;
    out[1] = in[1] / 32.0;
    out[2] = 0.0;
}

static void prueba_tipo1_precision_y_ss(void) {
    // 1. Precisión exacta (dx / m.a, dy / m.d) en camino por lotes alineado a ejes.
    Lienzo *l = lienzo_nuevo(1008, 1008, 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_FUNCION;
    def.dominio[0] = -2.0;
    def.dominio[1] = 2.0;
    def.dominio[2] = -2.0;
    def.dominio[3] = 2.0;
    def.ncomp = 3;
    def.fn_lote = fn_recoge_lote;
    Matriz m = {380.2195315152201, 0.0, 0.0, -380.2195315152201,
                625.9744257100825, 486.8519009844970};
    RecogeCoord rc = {0, 0, 0};
    COMPROBAR(sombra_dibujar(l, &def, m, (Rect){344, 0, 345, 1},
                             fn_recoge_coord, &rc) == A_OK &&
                  rc.visto,
              "tipo1 precisión eje 0° ejecutó");
    double esp_x = (344.5 - m.e) / m.a;
    double esp_y = (0.5 - m.f) / m.d;
    COMPROBAR(rc.ult_x == esp_x && rc.ult_y == esp_y,
              "tipo1 precisión 0° exacta: got (%.17g,%.17g) esp (%.17g,%.17g)",
              rc.ult_x, rc.ult_y, esp_x, esp_y);

    // 2. Precisión exacta con rotación de 90° (m.a == 0 && m.d == 0).
    Matriz m90 = {0.0, 380.2195315152201, -380.2195315152201, 0.0,
                  521.1480990155030, 625.9744257100825};
    rc = (RecogeCoord){0, 0, 0};
    COMPROBAR(sombra_dibujar(l, &def, m90, (Rect){10, 344, 11, 345},
                             fn_recoge_coord, &rc) == A_OK &&
                  rc.visto,
              "tipo1 precisión eje 90° ejecutó");
    esp_x = (344.5 - m90.f) / m90.b;
    esp_y = (10.5 - m90.e) / m90.c;
    COMPROBAR(rc.ult_x == esp_x && rc.ult_y == esp_y,
              "tipo1 precisión 90° exacta: got (%.17g,%.17g) esp (%.17g,%.17g)",
              rc.ult_x, rc.ult_y, esp_x, esp_y);
    lienzo_libre(l);

    // 3. Supersampling adaptativo 4x4 en alta frecuencia sin lote.
    Lienzo *ls = lienzo_nuevo(32, 32, 3);
    SombraDef ds = {0};
    ds.tipo = SOMBRA_FUNCION;
    ds.dominio[0] = 0.0;
    ds.dominio[1] = 32.0;
    ds.dominio[2] = 0.0;
    ds.dominio[3] = 32.0;
    ds.ncomp = 3;
    COMPROBAR(sombra_dibujar(ls, &ds, matriz_identidad(), (Rect){0, 0, 32, 32},
                             fn_alta_frec_ss, NULL) == A_OK,
              "tipo1 supersampling 4x4 ejecutó");
    // Sin SS el centro (x+0.5) daría R=255; con 4x4 (8 a 0 y 8 a 1) da R=128.
    comprobar_pixel(ls, 5, 16, 128, 132, 0, 2);
    comprobar_pixel(ls, 20, 8, 128, 68, 0, 2);
    lienzo_libre(ls);
}

static void prueba_axial_nulo(void) {
    Lienzo *l = lienzo_nuevo(16, 16, 4);
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[0] = 8;
    def.coords[1] = 8;
    def.coords[2] = 8;
    def.coords[3] = 8;
    def.extender[0] = 1;
    def.extender[1] = 1;
    def.ncomp = 3;
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 16, 16},
                                 fn_rampa, NULL);
    COMPROBAR(est == A_OK, "axial nulo devolvió %d", (int)est);
    comprobar_pixel(l, 8, 8, 0, 0, 0, 0);
    COMPROBAR(l->datos[(8 * 16 + 8) * 4 + 3] == 0, "axial nulo pintó alfa=%u",
              l->datos[(8 * 16 + 8) * 4 + 3]);
    lienzo_libre(l);
}

// Color constante: el tubo radial solo decide qué píxeles se pintan.
static void fn_roja(void *ctx, const double *in, double *out) {
    (void)ctx;
    (void)in;
    out[0] = 1.0;
    out[1] = 0.0;
    out[2] = 0.0;
}

// Array de funciones de una salida: el evaluador empaqueta ncomp canales.
static void fn_por_canal(void *ctx, const double *in, double *out) {
    (void)ctx;
    out[0] = in[0];
    out[1] = 0.0;
    out[2] = 1.0 - in[0];
}

static void prueba_radial_tubo(void) {
    Lienzo *l = lienzo_nuevo(200, 200, 3);
    SombraDef def = {0};
    memset(l->datos, 9, (size_t)200 * 200 * 3);
    def.tipo = SOMBRA_RADIAL;
    def.coords[0] = 50;
    def.coords[1] = 100;
    def.coords[2] = 55;
    def.coords[3] = 150;
    def.coords[4] = 100;
    def.coords[5] = 55;
    def.ncomp = 3;
    COMPROBAR(sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 200, 200},
                             fn_roja, NULL) == A_OK,
              "radial tubo devolvió error");
    // Los dos círculos de radio 55: el de la izquierda y el de la derecha.
    comprobar_pixel(l, 50, 45, 255, 0, 0, 0);
    comprobar_pixel(l, 150, 45, 255, 0, 0, 0);
    comprobar_pixel(l, 100, 100, 9, 9, 9, 0);
    lienzo_libre(l);
}

static void prueba_radial_circulos_iguales(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    SombraDef def = {0};
    memset(l->datos, 9, (size_t)100 * 100 * 3);
    def.tipo = SOMBRA_RADIAL;
    def.coords[0] = 50;
    def.coords[1] = 50;
    def.coords[2] = 20;
    def.coords[3] = 50;
    def.coords[4] = 50;
    def.coords[5] = 20;
    def.ncomp = 3;
    COMPROBAR(sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100},
                             fn_roja, NULL) == A_OK,
              "radial de círculos iguales devolvió error");
    // El centro no está en la circunferencia: no se rellena el disco.
    comprobar_pixel(l, 50, 50, 9, 9, 9, 0);
    lienzo_libre(l);
}

static void prueba_axial_por_canal(void) {
    Lienzo *l = lienzo_nuevo(100, 10, 3);
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[2] = 100;
    def.ncomp = 3;
    COMPROBAR(sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 10},
                             fn_por_canal, NULL) == A_OK,
              "axial por canal devolvió error");
    comprobar_pixel(l, 50, 5, 129, 0, 126, 1);
    lienzo_libre(l);
}

static void prueba_malla_por_canal(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    SombraDef def = {0};
    flujo_init(&f);
    // Tres vértices con t = 0, 1 y 0.5; /Function pinta (t, 0, 1-t).
    flujo_bits(&f, 0, 2);
    flujo_bits(&f, 0, 8);
    flujo_bits(&f, 0, 8);
    flujo_bits(&f, 0, 8);
    flujo_bits(&f, 0, 6);
    flujo_bits(&f, 0, 2);
    flujo_bits(&f, 100, 8);
    flujo_bits(&f, 0, 8);
    flujo_bits(&f, 255, 8);
    flujo_bits(&f, 0, 6);
    flujo_bits(&f, 0, 2);
    flujo_bits(&f, 0, 8);
    flujo_bits(&f, 100, 8);
    flujo_bits(&f, 128, 8);
    flujo_bits(&f, 0, 6);
    def.tipo = SOMBRA_MALLA_LIBRE;
    def.ncomp = 3;
    def.con_funcion = 1;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.bits_flag = 2;
    const double dec[6] = {0, 255, 0, 255, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    COMPROBAR(sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100},
                             fn_por_canal, NULL) == A_OK,
              "malla por canal devolvió error");
    // (10, 10): lam = (0.79, 0.105, 0.105), t ≈ 0.158, color (t, 0, 1-t).
    comprobar_pixel(l, 10, 10, 40, 0, 215, 8);
    lienzo_libre(l);
}

static void prueba_parche_medio_punto(void) {
    Lienzo *l = lienzo_nuevo(40, 40, 3);
    FlujoBits f;
    SombraDef def = {0};
    const double pts[12][2] = {
        {20.0, 20.0}, {20.0, 20.0 + 0.5 / 3}, {20.0, 20.0 + 1.0 / 3}, {20.0, 20.5},
        {20.0 + 0.5 / 3, 20.5}, {20.0 + 1.0 / 3, 20.5}, {20.5, 20.5},
        {20.5, 20.0 + 1.0 / 3}, {20.5, 20.0 + 0.5 / 3}, {20.5, 20.0},
        {20.0 + 1.0 / 3, 20.0}, {20.0 + 0.5 / 3, 20.0},
    };
    memset(l->datos, 9, (size_t)40 * 40 * 3);
    flujo_init(&f);
    flujo_bits(&f, 0, 2);
    for (int i = 0; i < 12; i++) {
        flujo_bits(&f, (unsigned)(pts[i][0] / 255.0 * 65535.0 + 0.5), 16);
        flujo_bits(&f, (unsigned)(pts[i][1] / 255.0 * 65535.0 + 0.5), 16);
    }
    for (int i = 0; i < 4; i++) {
        flujo_bits(&f, 255, 8);
        flujo_bits(&f, 0, 8);
        flujo_bits(&f, 0, 8);
    }
    def.tipo = SOMBRA_PARCHE_COONS;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 16;
    def.bits_comp = 8;
    def.bits_flag = 2;
    def.vertices_parche = 12;
    const double dec[10] = {0, 255, 0, 255, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    COMPROBAR(sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 40, 40},
                             NULL, NULL) == A_OK,
              "parche de medio punto devolvió error");
    comprobar_pixel(l, 20, 20, 255, 0, 0, 0);
    comprobar_pixel(l, 0, 0, 9, 9, 9, 0);
    lienzo_libre(l);
}

static void prueba_ncomp_cuarenta(void) {
    Lienzo *l = lienzo_nuevo(8, 8, 3);
    SombraDef def = {0};
    memset(l->datos, 7, (size_t)8 * 8 * 3);
    def.tipo = SOMBRA_AXIAL;
    def.coords[2] = 8;
    def.ncomp = 40;
    COMPROBAR(sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 8, 8},
                             fn_roja, NULL) == A_ERR_FORMATO,
              "ncomp 40 debería rechazarse");
    comprobar_pixel(l, 4, 4, 7, 7, 7, 0);
    lienzo_libre(l);
}

static void prueba_parche_banderas(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    flujo_init(&f);
    const double pts[12][2] = {
        {0, 0},           {0, 100.0 / 3}, {0, 200.0 / 3}, {0, 100},
        {100.0 / 3, 100}, {200.0 / 3, 100}, {100, 100},
        {100, 200.0 / 3}, {100, 100.0 / 3}, {100, 0},
        {200.0 / 3, 0},   {100.0 / 3, 0},
    };
    // Flag 252 (0xFC): sus 2 bits bajos valen 0 (ISO 32000-1 §8.7.4.5.7).
    flujo_bits(&f, 252, 8);
    for (int i = 0; i < 12; i++) {
        flujo_bits(&f, (unsigned)lround(pts[i][0] * 255.0 / 100.0), 8);
        flujo_bits(&f, (unsigned)lround(pts[i][1] * 255.0 / 100.0), 8);
    }
    static const unsigned col[4][3] = {
        {0, 0, 128}, {0, 255, 128}, {255, 255, 128}, {255, 0, 128},
    };
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 3; k++) flujo_bits(&f, col[i][k], 8);
    SombraDef def = {0};
    def.tipo = SOMBRA_PARCHE_COONS;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.bits_flag = 8;
    def.vertices_parche = 12;
    const double dec[10] = {0, 100, 0, 100, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "parche flag 252 devolvió %d", (int)est);
    comprobar_pixel(l, 25, 75, 65, 193, 128, 3);
    comprobar_pixel(l, 50, 50, 129, 129, 128, 3);
    lienzo_libre(l);
}

int main(void) {
    prueba_tipo1();
    prueba_tipo1_dominio();
    prueba_tipo1_matriz();
    prueba_tipo1_rotacion();
    prueba_tipo1_suave();
    prueba_tipo2();
    prueba_tipo2_sin_extender();
    prueba_axial_nulo();
    prueba_tipo3();
    prueba_tipo3_sin_extender();
    prueba_tipo5();
    prueba_tipo5_16();
    prueba_tipo5_columnas_absurda();
    prueba_tipo4();
    prueba_tipo4_abanico();
    prueba_pliegue();
    prueba_mascara();
    prueba_interior();
    prueba_borde_cobertura();
    prueba_tipo6();
    prueba_tipo7();
    prueba_color();
    prueba_cmyk();
    prueba_gris();
    prueba_rgba();
    prueba_recorte();
    prueba_preparado();
    prueba_errores();
    prueba_dominio_y_fondo();
    prueba_tipo1_precision_y_ss();
    prueba_radial_tubo();
    prueba_radial_circulos_iguales();
    prueba_axial_por_canal();
    prueba_malla_por_canal();
    prueba_parche_medio_punto();
    prueba_parche_banderas();
    prueba_ncomp_cuarenta();
    if (fallos) {
        printf("%d fallos\n", fallos);
        return 1;
    }
    printf("todas las pruebas de sombra pasan\n");
    return 0;
}
