// test_sombra.c: pruebas del módulo de sombreados con funciones y mallas
// analíticas de resultado conocido (gradientes lineales, retículas regulares y
// parches planos). Devuelve 0 si todo pasa.
#include "sombra.h"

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
    const double dec[10] = {0, 100, 0, 100, 0, 1, 0, 1, 0, 1};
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

// ---------------------------------------------------------------- tipo 4

static void vertice4(FlujoBits *f, int flag, int x, int y, int r, int g, int b) {
    flujo_bits(f, (unsigned)flag, 2);
    flujo_bits(f, (unsigned)x, 8);
    flujo_bits(f, (unsigned)y, 8);
    flujo_bits(f, (unsigned)r, 8);
    flujo_bits(f, (unsigned)g, 8);
    flujo_bits(f, (unsigned)b, 8);
}

static void prueba_tipo4(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    flujo_init(&f);
    vertice4(&f, 0, 0, 0, 255, 0, 0);
    vertice4(&f, 0, 100, 0, 0, 255, 0);
    vertice4(&f, 0, 0, 100, 0, 0, 255);
    vertice4(&f, 1, 100, 100, 255, 255, 0);  // abanico desde el primer vértice
    SombraDef def = {0};
    def.tipo = SOMBRA_MALLA_LIBRE;
    def.ncomp = 3;
    def.datos = f.datos;
    def.datos_len = flujo_bytes(&f);
    def.bits_coord = 8;
    def.bits_comp = 8;
    def.bits_flag = 2;
    const double dec[10] = {0, 100, 0, 100, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo 4 devolvió %d", (int)est);
    comprobar_pixel(l, 10, 10, 201, 27, 27, 3);
    comprobar_pixel(l, 80, 80, 156, 156, 50, 3);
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
    const double dec[10] = {0, 100, 0, 100, 0, 1, 0, 1, 0, 1};
    memcpy(def.decode, dec, sizeof dec);
    sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    comprobar_pixel(l, 10, 10, 255, 255, 0, 1);
    lienzo_libre(l);
}

// ---------------------------------------------------------------- tipos 6 y 7

// Escribe un parche: un flag y luego los vértices (x, y, r, g, b) ya dados.
static void parche(FlujoBits *f, int flag, int nvert, const double (*pts)[2]) {
    flujo_bits(f, (unsigned)flag, 2);
    for (int i = 0; i < nvert; i++) {
        flujo_bits(f, (unsigned)(pts[i][0] / 100.0 * 255.0 + 0.5), 8);
        flujo_bits(f, (unsigned)(pts[i][1] / 100.0 * 255.0 + 0.5), 8);
        flujo_bits(f, (unsigned)(pts[i][0] / 100.0 * 255.0 + 0.5), 8);
        flujo_bits(f, (unsigned)(pts[i][1] / 100.0 * 255.0 + 0.5), 8);
        flujo_bits(f, 128, 8);
    }
}

static void prueba_tipo6(void) {
    Lienzo *l = lienzo_nuevo(100, 100, 3);
    FlujoBits f;
    flujo_init(&f);
    // Control en la superficie bilineal (100u, 100v), color (u, v, 0.5).
    const double pts[12][2] = {
        {0, 0},           {100.0 / 3, 0}, {200.0 / 3, 0}, {100, 0},
        {100, 100.0 / 3}, {100, 200.0 / 3}, {100, 100},
        {200.0 / 3, 100}, {100.0 / 3, 100}, {0, 100},
        {0, 200.0 / 3},   {0, 100.0 / 3},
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
    // Rejilla 4x4 de la misma superficie bilineal: p[4*j + i].
    double pts[16][2];
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) {
            pts[4 * j + i][0] = 100.0 * i / 3.0;
            pts[4 * j + i][1] = 100.0 * j / 3.0;
        }
    parche(&f, 0, 16, (const double(*)[2])pts);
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
    COMPROBAR(fabsf(rgb[0] - 1.0f) < 1e-6f && fabsf(rgb[1]) < 1e-6f && fabsf(rgb[2]) < 1e-6f,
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
    comprobar_pixel(l, 5, 5, 255, 0, 0, 0);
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

int main(void) {
    prueba_tipo1();
    prueba_tipo1_dominio();
    prueba_tipo1_matriz();
    prueba_tipo1_rotacion();
    prueba_tipo1_suave();
    prueba_tipo2();
    prueba_tipo2_sin_extender();
    prueba_tipo3();
    prueba_tipo3_sin_extender();
    prueba_tipo5();
    prueba_tipo5_16();
    prueba_tipo4();
    prueba_pliegue();
    prueba_tipo6();
    prueba_tipo7();
    prueba_color();
    prueba_cmyk();
    prueba_gris();
    prueba_rgba();
    prueba_recorte();
    prueba_preparado();
    prueba_errores();
    if (fallos) {
        printf("%d fallos\n", fallos);
        return 1;
    }
    printf("todas las pruebas de sombra pasan\n");
    return 0;
}
