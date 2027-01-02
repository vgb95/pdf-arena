// Pruebas de los espacios de color y de la conversión a RGB.
//
// Casi todas no necesitan pdf.h: usan los constructores directos de color.h.
// Cubren las conversiones conocidas de Gray, RGB, CMYK, CalGray, CalRGB, Lab,
// Indexed, ICCBased, Separation y DeviceN, y comprueban que la ruta rápida por
// píxel coincide con la general. La última construye un PDF mínimo con una
// función que se referencia a sí misma y lo abre con pdf_abrir.
#define _POSIX_C_SOURCE 200809L

#include "color.h"
#include "pdf.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fallos;
static int comprobaciones;

static void comprueba(int condicion, const char *que) {
    comprobaciones++;
    if (!condicion) {
        fallos++;
        printf("FALLO: %s\n", que);
    }
}

// Comprueba el resultado general y el de la ruta rápida contra el esperado.
static void espera_rgb(const char *que, const ColorEspacio *cs, const float *entrada, int n,
                      int r, int g, int b, int tolerancia) {
    uint8_t rgb[3];
    uint8_t rapido[3];
    int falla;
    color_convertir(cs, entrada, n, rgb);
    color_convertir_uno(cs, entrada, rapido);
    falla = abs((int)rgb[0] - r) > tolerancia || abs((int)rgb[1] - g) > tolerancia ||
            abs((int)rgb[2] - b) > tolerancia;
    comprobaciones++;
    if (falla) {
        fallos++;
        printf("FALLO: %s: %d,%d,%d; esperado %d,%d,%d\n", que, (int)rgb[0], (int)rgb[1],
               (int)rgb[2], r, g, b);
    }
    falla = abs((int)rapido[0] - r) > tolerancia || abs((int)rapido[1] - g) > tolerancia ||
            abs((int)rapido[2] - b) > tolerancia;
    comprobaciones++;
    if (falla) {
        fallos++;
        printf("FALLO: %s (rápida): %d,%d,%d; esperado %d,%d,%d\n", que, (int)rapido[0],
               (int)rapido[1], (int)rapido[2], r, g, b);
    }
}

static void prueba_gray(void) {
    const float cero[1] = {0.0f};
    const float medio[1] = {0.5f};
    const float uno[1] = {1.0f};
    const float fuera[1] = {2.0f};
    ColorEspacio *cs = color_gray();
    comprueba(cs != NULL, "color_gray crea el espacio");
    comprueba(color_componentes(cs) == 1, "DeviceGray tiene 1 componente");
    espera_rgb("DeviceGray 0", cs, cero, 1, 0, 0, 0, 0);
    espera_rgb("DeviceGray 0.5", cs, medio, 1, 128, 128, 128, 0);
    espera_rgb("DeviceGray 1", cs, uno, 1, 255, 255, 255, 0);
    espera_rgb("DeviceGray recorta 2", cs, fuera, 1, 255, 255, 255, 0);
    color_espacio_libre(cs);
}

static void prueba_rgb(void) {
    const float rojo[3] = {1.0f, 0.0f, 0.0f};
    const float medios[3] = {0.2f, 0.4f, 0.6f};
    const float fuera[3] = {-0.5f, 2.0f, 0.5f};
    ColorEspacio *cs = color_rgb();
    comprueba(color_componentes(cs) == 3, "DeviceRGB tiene 3 componentes");
    espera_rgb("DeviceRGB rojo", cs, rojo, 3, 255, 0, 0, 0);
    espera_rgb("DeviceRGB medios", cs, medios, 3, 51, 102, 153, 0);
    espera_rgb("DeviceRGB recorta", cs, fuera, 3, 0, 255, 128, 0);
    color_espacio_libre(cs);
}

static void prueba_cmyk(void) {
    const float blanco[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float negro[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const float rojo[4] = {0.0f, 1.0f, 1.0f, 0.0f};
    const float cian_medio[4] = {0.5f, 0.0f, 0.0f, 0.0f};
    ColorEspacio *cs = color_cmyk();
    comprueba(color_componentes(cs) == 4, "DeviceCMYK tiene 4 componentes");
    espera_rgb("DeviceCMYK blanco", cs, blanco, 4, 255, 255, 255, 0);
    espera_rgb("DeviceCMYK negro", cs, negro, 4, 35, 31, 32, 0);
    espera_rgb("DeviceCMYK rojo", cs, rojo, 4, 237, 28, 36, 0);
    espera_rgb("DeviceCMYK cian medio", cs, cian_medio, 4, 128, 214, 247, 0);
    color_espacio_libre(cs);
}

static void prueba_calgray(void) {
    const float d65[3] = {0.9505f, 1.0f, 1.089f};
    const float negro[3] = {0.0f, 0.0f, 0.0f};
    const float cero[1] = {0.0f};
    const float medio[1] = {0.5f};
    const float uno[1] = {1.0f};
    ColorEspacio *cs = color_calgray(d65, negro, 1.0f);
    comprueba(color_componentes(cs) == 1, "CalGray tiene 1 componente");
    espera_rgb("CalGray 0", cs, cero, 1, 0, 0, 0, 1);
    espera_rgb("CalGray 0.5", cs, medio, 1, 188, 188, 188, 1);
    espera_rgb("CalGray 1", cs, uno, 1, 255, 255, 255, 1);
    color_espacio_libre(cs);
}

static void prueba_calrgb(void) {
    const float d65[3] = {0.9505f, 1.0f, 1.089f};
    const float negro[3] = {0.0f, 0.0f, 0.0f};
    const float gamma[3] = {1.0f, 1.0f, 1.0f};
    const float matriz[9] = {0.9505f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.089f};
    const float medio[3] = {0.5f, 0.5f, 0.5f};
    const float blanco[3] = {1.0f, 1.0f, 1.0f};
    ColorEspacio *cs = color_calrgb(d65, negro, gamma, matriz);
    comprueba(color_componentes(cs) == 3, "CalRGB tiene 3 componentes");
    espera_rgb("CalRGB 0.5", cs, medio, 3, 188, 188, 188, 1);
    espera_rgb("CalRGB blanco", cs, blanco, 3, 255, 255, 255, 1);
    color_espacio_libre(cs);
}

static void prueba_lab(void) {
    const float d50[3] = {0.9642f, 1.0f, 0.8249f};
    const float negro[3] = {0.0f, 0.0f, 0.0f};
    const float blanco[3] = {100.0f, 0.0f, 0.0f};
    const float verde[3] = {50.0f, -60.0f, 40.0f};
    uint8_t rgb[3];
    ColorEspacio *cs = color_lab(d50, -100.0f, 100.0f);
    comprueba(color_componentes(cs) == 3, "Lab tiene 3 componentes");
    espera_rgb("Lab negro", cs, negro, 3, 0, 0, 0, 0);
    // El blanco D50 del espacio se adapta al D65 de sRGB: sale blanco puro.
    espera_rgb("Lab blanco", cs, blanco, 3, 255, 255, 255, 1);
    color_convertir(cs, verde, 3, rgb);
    comprueba(rgb[1] > rgb[0], "Lab con a negativo saca más verde que rojo");
    color_espacio_libre(cs);
}

static void prueba_indexado(void) {
    static const uint8_t consulta[6] = {255, 0, 0, 0, 0, 255};
    const float cero[1] = {0.0f};
    const float uno[1] = {1.0f};
    const float medio[1] = {0.6f};
    const float grande[1] = {9.0f};
    ColorEspacio *base = color_rgb();
    ColorEspacio *cs = color_indexado(base, 1, consulta, sizeof consulta);
    comprueba(cs != NULL, "color_indexado crea el espacio");
    comprueba(color_componentes(cs) == 1, "Indexed tiene 1 componente de entrada");
    espera_rgb("Indexed 0", cs, cero, 1, 255, 0, 0, 0);
    espera_rgb("Indexed 1", cs, uno, 1, 0, 0, 255, 0);
    espera_rgb("Indexed 0.6 redondea a 1", cs, medio, 1, 0, 0, 255, 0);
    espera_rgb("Indexed recorta a hival", cs, grande, 1, 0, 0, 255, 0);
    color_espacio_libre(cs);
}

static int tinte_negro(void *ctx, int n_in, const float *in, int n_out, float *out) {
    int i;
    (void)ctx;
    (void)n_in;
    for (i = 0; i < n_out; i++) out[i] = 0.0f;
    if (n_out > 3) out[3] = in[0];
    return 1;
}

static void prueba_separation(void) {
    const float cero[1] = {0.0f};
    const float medio[1] = {0.5f};
    const float uno[1] = {1.0f};
    ColorEspacio *alterno = color_cmyk();
    ColorEspacio *cs = color_separation(alterno, tinte_negro, NULL);
    comprueba(cs != NULL, "color_separation crea el espacio");
    comprueba(color_componentes(cs) == 1, "Separation tiene 1 componente de entrada");
    espera_rgb("Separation 0", cs, cero, 1, 255, 255, 255, 1);
    espera_rgb("Separation 0.5", cs, medio, 1, 145, 143, 143, 1);
    espera_rgb("Separation 1", cs, uno, 1, 35, 31, 32, 1);
    color_espacio_libre(cs);
}

static int tinte_directo(void *ctx, int n_in, const float *in, int n_out, float *out) {
    int i;
    (void)ctx;
    for (i = 0; i < n_out; i++) out[i] = i < n_in ? in[i] : 0.0f;
    return 1;
}

static void prueba_devicen(void) {
    const float rojo[2] = {1.0f, 0.0f};
    const float verde[2] = {0.0f, 1.0f};
    const float mezcla[2] = {0.25f, 0.75f};
    ColorEspacio *alterno = color_rgb();
    ColorEspacio *cs = color_devicen(alterno, 2, tinte_directo, NULL);
    comprueba(cs != NULL, "color_devicen crea el espacio");
    comprueba(color_componentes(cs) == 2, "DeviceN tiene 2 componentes de entrada");
    espera_rgb("DeviceN rojo", cs, rojo, 2, 255, 0, 0, 0);
    espera_rgb("DeviceN verde", cs, verde, 2, 0, 255, 0, 0);
    espera_rgb("DeviceN mezcla", cs, mezcla, 2, 64, 191, 0, 0);
    color_espacio_libre(cs);
}

static void prueba_iccbased(void) {
    const float medio[1] = {0.5f};
    const float nada[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float gris[4] = {0.2f, 0.4f, 0.6f, 0.5f};
    ColorEspacio *cs = color_iccbased(color_gray(), 1);
    comprueba(color_componentes(cs) == 1, "ICCBased con /Alternate gris tiene 1 componente");
    espera_rgb("ICCBased gris 0.5", cs, medio, 1, 128, 128, 128, 1);
    color_espacio_libre(cs);
    // Sin alternativo, /N decide el espacio por defecto: 4 componentes es CMYK.
    cs = color_iccbased(NULL, 4);
    comprueba(color_componentes(cs) == 4, "ICCBased sin alternativo usa /N");
    espera_rgb("ICCBased N=4 blanco", cs, nada, 4, 255, 255, 255, 0);
    espera_rgb("ICCBased N=4 gris", cs, gris, 4, 117, 86, 59, 0);
    color_espacio_libre(cs);
}

// --- tablas de CalGray y CalRGB frente al cálculo directo, tolerancia 1/255 ---

// Cuantiza a 8 bits como color_byte, en doble precisión.
static int byte_directo(double x) {
    if (!(x > 0.0)) return 0;
    if (x >= 1.0) return 255;
    return (int)(x * 255.0 + 0.5);
}

static double lineal_a_srgb_d(double c) {
    if (!(c > 0.0)) return 0.0;
    if (c <= 0.0031308) return 12.92 * c;
    return 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

static void xyz_a_rgb_directo(const double xyz[3], int rgb[3]) {
    double r[3];
    r[0] = 3.2406 * xyz[0] - 1.5372 * xyz[1] - 0.4986 * xyz[2];
    r[1] = -0.9689 * xyz[0] + 1.8758 * xyz[1] + 0.0415 * xyz[2];
    r[2] = 0.0557 * xyz[0] - 0.2040 * xyz[1] + 1.0570 * xyz[2];
    rgb[0] = byte_directo(lineal_a_srgb_d(r[0]));
    rgb[1] = byte_directo(lineal_a_srgb_d(r[1]));
    rgb[2] = byte_directo(lineal_a_srgb_d(r[2]));
}

static void calgray_directo(const float blanco[3], const float negro[3], float gamma, float x,
                            int rgb[3]) {
    double a = x;
    double n = negro[0];
    double xyz[3];
    int i;
    if (a < n) a = 0.0;
    else if (n < 1.0) a = (a - n) / (1.0 - n);
    a = a > 0.0 ? pow(a, gamma) : 0.0;
    for (i = 0; i < 3; i++) xyz[i] = (double)blanco[i] * a;
    xyz_a_rgb_directo(xyz, rgb);
}

static void calrgb_directo(const float blanco[3], const float negro[3], const float gamma[3],
                           const float matriz[9], const float entrada[3], int rgb[3]) {
    double comp[3];
    double xyz[3];
    int i;
    (void)blanco;
    for (i = 0; i < 3; i++) {
        double v = entrada[i];
        double n = negro[i];
        if (!(v > 0.0)) v = 0.0;
        else if (v > 1.0) v = 1.0;
        if (v < n) v = 0.0;
        else if (n < 1.0) v = (v - n) / (1.0 - n);
        comp[i] = pow(v, gamma[i]);
    }
    xyz[0] = matriz[0] * comp[0] + matriz[3] * comp[1] + matriz[6] * comp[2];
    xyz[1] = matriz[1] * comp[0] + matriz[4] * comp[1] + matriz[7] * comp[2];
    xyz[2] = matriz[2] * comp[0] + matriz[5] * comp[1] + matriz[8] * comp[2];
    xyz_a_rgb_directo(xyz, rgb);
}

// Compara la conversión tabulada con el cálculo directo (tolerancia 1/255).
static void espera_tabla(const char *que, const ColorEspacio *cs, const float *entrada, int n,
                         const int esperado[3]) {
    uint8_t rgb[3];
    color_convertir(cs, entrada, n, rgb);
    comprobaciones++;
    if (abs((int)rgb[0] - esperado[0]) > 1 || abs((int)rgb[1] - esperado[1]) > 1 ||
        abs((int)rgb[2] - esperado[2]) > 1) {
        fallos++;
        printf("FALLO: %s: %d,%d,%d; cálculo directo %d,%d,%d\n", que, (int)rgb[0], (int)rgb[1],
               (int)rgb[2], esperado[0], esperado[1], esperado[2]);
    }
}

static void prueba_tabla_calgray(void) {
    const float d65[3] = {0.9505f, 1.0f, 1.089f};
    const float negro[3] = {0.1f, 0.1f, 0.1f};
    ColorEspacio *cs = color_calgray(d65, negro, 2.2f);
    int k;
    comprueba(cs != NULL, "CalGray con tabla se crea");
    // Entre nodos (k - 0.5)/255 se prueba la interpolación, y los extremos
    // cubren valores negativos y mayores que 1.
    for (k = 0; k <= 257; k++) {
        float x = ((float)k - 0.5f) / 255.0f;
        int esperado[3];
        char que[64];
        calgray_directo(d65, negro, 2.2f, x, esperado);
        snprintf(que, sizeof que, "tabla CalGray %d/255", k);
        espera_tabla(que, cs, &x, 1, esperado);
    }
    color_espacio_libre(cs);
}

static void prueba_tabla_calrgb(void) {
    const float d65[3] = {0.9505f, 1.0f, 1.089f};
    const float negro[3] = {0.05f, 0.1f, 0.2f};
    const float gamma[3] = {1.8f, 2.2f, 2.6f};
    const float matriz[9] = {0.4124f, 0.2126f, 0.0193f,
                            0.3576f, 0.7152f, 0.1192f,
                            0.1805f, 0.0722f, 0.9505f};
    ColorEspacio *cs = color_calrgb(d65, negro, gamma, matriz);
    int r, g, b;
    comprueba(cs != NULL, "CalRGB con tabla se crea");
    for (r = 0; r <= 255; r += 15) {
        for (g = 0; g <= 255; g += 17) {
            for (b = 0; b <= 255; b += 19) {
                float entrada[3];
                int esperado[3];
                char que[64];
                // Desplazados media entrada: se prueba la interpolación
                // entre nodos, no solo los nodos de la tabla.
                entrada[0] = ((float)r + 0.5f) / 255.0f;
                entrada[1] = ((float)g + 0.5f) / 255.0f;
                entrada[2] = ((float)b + 0.5f) / 255.0f;
                calrgb_directo(d65, negro, gamma, matriz, entrada, esperado);
                snprintf(que, sizeof que, "tabla CalRGB %d,%d,%d", r, g, b);
                espera_tabla(que, cs, entrada, 3, esperado);
            }
        }
    }
    {
        const float fuera[3] = {-0.5f, 1.5f, 0.5f};
        int esperado[3];
        calrgb_directo(d65, negro, gamma, matriz, fuera, esperado);
        espera_tabla("tabla CalRGB fuera de 0..1", cs, fuera, 3, esperado);
    }
    color_espacio_libre(cs);
}

static void prueba_adaptacion(void) {
    const float d50[3] = {0.9642f, 1.0f, 0.8249f};
    const float negro[3] = {0.0f, 0.0f, 0.0f};
    const float gamma[3] = {1.0f, 1.0f, 1.0f};
    const float matriz[9] = {0.9642f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.8249f};
    const float blanco[3] = {1.0f, 1.0f, 1.0f};
    const float uno[1] = {1.0f};
    ColorEspacio *cs = color_calrgb(d50, negro, gamma, matriz);
    espera_rgb("CalRGB blanco D50 se adapta a blanco", cs, blanco, 3, 255, 255, 255, 1);
    color_espacio_libre(cs);
    cs = color_calgray(d50, negro, 1.0f);
    espera_rgb("CalGray blanco D50 se adapta a blanco", cs, uno, 1, 255, 255, 255, 1);
    color_espacio_libre(cs);
}

static int rgb_igual(const uint8_t a[3], const uint8_t b[3]) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
}

static void prueba_lab_rango(void) {
    const float d50[3] = {0.9642f, 1.0f, 0.8249f};
    const float rango[4] = {-50.0f, 50.0f, -20.0f, 20.0f};
    const float a_fuera[3] = {50.0f, 80.0f, 0.0f};
    const float a_tope[3] = {50.0f, 50.0f, 0.0f};
    const float b_fuera[3] = {50.0f, 0.0f, 80.0f};
    const float b_tope[3] = {50.0f, 0.0f, 20.0f};
    const float a_medio[3] = {50.0f, 30.0f, 0.0f};
    const float a_en_rango_b[3] = {50.0f, 20.0f, 0.0f};
    uint8_t r80[3], r50[3], b80[3], b20[3], a30[3], a20[3];
    ColorEspacio *cs = color_lab_rango(d50, rango);
    comprueba(cs != NULL, "color_lab_rango crea el espacio");
    color_convertir(cs, a_fuera, 3, r80);
    color_convertir(cs, a_tope, 3, r50);
    color_convertir(cs, b_fuera, 3, b80);
    color_convertir(cs, b_tope, 3, b20);
    color_convertir(cs, a_medio, 3, a30);
    color_convertir(cs, a_en_rango_b, 3, a20);
    comprueba(rgb_igual(r80, r50), "Lab recorta a con su rango");
    comprueba(rgb_igual(b80, b20), "Lab recorta b con su rango");
    comprueba(!rgb_igual(a30, a20), "el rango de b no recorta a");
    color_espacio_libre(cs);
}

static void prueba_indexado_hival_grande(void) {
    const int hival = 300;
    const float i255[1] = {255.0f};
    const float i256[1] = {256.0f};
    const float i300[1] = {300.0f};
    uint8_t *consulta = calloc((size_t)hival + 1, 3);
    ColorEspacio *cs;
    comprueba(consulta != NULL, "hay memoria para la consulta de 300 colores");
    if (!consulta) return;
    consulta[255 * 3] = 255;      // índice 255: rojo
    consulta[256 * 3 + 1] = 255;  // índice 256: verde
    consulta[300 * 3 + 2] = 255;  // índice 300: azul
    cs = color_indexado(color_rgb(), hival, consulta, ((size_t)hival + 1) * 3);
    comprueba(cs != NULL, "color_indexado con hival 300 se crea");
    // Con hival > 255 no hay tabla rápida: la ruta por píxel no puede
    // recortar el índice y los tres colores deben salir distintos.
    espera_rgb("Indexed hival 300, 255", cs, i255, 1, 255, 0, 0, 0);
    espera_rgb("Indexed hival 300, 256", cs, i256, 1, 0, 255, 0, 0);
    espera_rgb("Indexed hival 300, 300", cs, i300, 1, 0, 0, 255, 0);
    color_espacio_libre(cs);
    free(consulta);
}

static void prueba_indexado_hival_maximo(void) {
    const int hival = 65535;
    const float i65535[1] = {65535.0f};
    uint8_t *consulta = calloc((size_t)hival + 1, 3);
    ColorEspacio *cs;
    comprueba(consulta != NULL, "hay memoria para la consulta de 65536 colores");
    if (!consulta) return;
    consulta[(size_t)hival * 3 + 2] = 255;  // el último índice: azul
    cs = color_indexado(color_rgb(), hival, consulta, ((size_t)hival + 1) * 3);
    comprueba(cs != NULL, "color_indexado con hival 65535 se crea");
    // El índice se multiplica por n_base en size_t: el último color no puede
    // salir de otra entrada de la consulta.
    espera_rgb("Indexed hival 65535", cs, i65535, 1, 0, 0, 255, 0);
    color_espacio_libre(cs);
    free(consulta);
}

static void prueba_indexado_base_mas_ancha(void) {
    static const uint8_t consulta[2] = {255, 0};
    const float cero[1] = {0.0f};
    const float uno[1] = {1.0f};
    ColorEspacio *base = color_iccbased(color_rgb(), 1);  // /N 1, alternativo RGB
    ColorEspacio *cs = color_indexado(base, 1, consulta, sizeof consulta);
    comprueba(cs != NULL, "color_indexado con base más ancha se crea");
    espera_rgb("Indexed base ancha 0", cs, cero, 1, 255, 0, 0, 0);
    espera_rgb("Indexed base ancha 1", cs, uno, 1, 0, 0, 0, 0);
    color_espacio_libre(cs);
}

static void prueba_iccbased_menos_componentes(void) {
    const float rojo[1] = {1.0f};
    uint8_t rgb[3];
    ColorEspacio *cs = color_iccbased(color_rgb(), 1);
    color_convertir(cs, rojo, 1, rgb);
    comprueba(rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 0,
              "ICCBased con /N 1 y alternativo RGB rellena con 0 lo que no llega");
    color_espacio_libre(cs);
}

static void prueba_componentes_que_faltan(void) {
    const float solo_rojo[1] = {1.0f};
    uint8_t rgb[3];
    ColorEspacio *cs = color_rgb();
    color_convertir(cs, solo_rojo, 1, rgb);
    comprueba(rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 0,
              "los componentes que faltan valen 0");
    color_espacio_libre(cs);
}

static void prueba_sin_espacio(void) {
    uint8_t rgb[3] = {1, 1, 1};
    color_convertir(NULL, NULL, 0, rgb);
    comprueba(rgb[0] == 0 && rgb[1] == 0 && rgb[2] == 0, "sin espacio se pinta negro");
    comprueba(color_componentes(NULL) == 0, "sin espacio no hay componentes");
    comprueba(color_espacio(NULL, NULL) == NULL, "sin objeto no hay espacio");
}

// --- función que se referencia a sí misma ---------------------------------
//
// Una función tipo 3 cuyo /Functions apunta a ella misma por referencia
// indirecta. Antes de acotar la profundidad, funcion_pdf la seguía sin fin y
// desbordaba la pila. El PDF se construye a mano y se abre con pdf_abrir, como
// en las pruebas de pdf.

typedef struct {
    char *p;
    size_t n, cap;
} Buf;

static void b_reservar(Buf *b, size_t extra) {
    size_t necesitado, cap;
    char *p;
    if (extra > SIZE_MAX - b->n) {
        fprintf(stderr, "color: desbordamiento\n");
        exit(2);
    }
    necesitado = b->n + extra;
    if (necesitado <= b->cap) return;
    cap = b->cap ? b->cap : 256;
    while (cap < necesitado) cap *= 2;
    p = realloc(b->p, cap);
    if (!p) {
        fprintf(stderr, "color: sin memoria\n");
        exit(2);
    }
    b->p = p;
    b->cap = cap;
}

static void b_datos(Buf *b, const char *d, size_t n) {
    b_reservar(b, n);
    if (n) memcpy(b->p + b->n, d, n);
    b->n += n;
}

static void b_texto(Buf *b, const char *s) {
    b_datos(b, s, strlen(s));
}

// Añade "N 0 obj ... endobj" y apunta el desplazamiento de la cabecera.
static void b_objeto(Buf *b, size_t *off, int num, const char *cuerpo) {
    char cab[48];
    int n;
    off[num] = b->n;
    n = snprintf(cab, sizeof cab, "%d 0 obj\n", num);
    b_datos(b, cab, (size_t)n);
    b_texto(b, cuerpo);
    b_texto(b, "\nendobj\n");
}

static void prueba_funcion_ciclica(void) {
    enum { N_OBJ = 5 };  // 0 libre, 1 catálogo, 2 páginas, 3 función, 4 espacio
    size_t off[N_OBJ] = {0};
    Buf b = {0};
    char ruta[4096];
    char linea[128];
    const char *dir = getenv("TMPDIR");
    PdfDoc *d = NULL;
    ColorEspacio *cs;
    const float medio[1] = {0.5f};
    uint8_t rgb[3];
    size_t escrito = 0, inicio;
    int fd, i, n;
    if (!dir || !*dir) dir = ".";
    b_texto(&b, "%PDF-1.4\n");
    b_objeto(&b, off, 1, "<< /Type /Catalog /Pages 2 0 R /X 4 0 R >>");
    b_objeto(&b, off, 2, "<< /Type /Pages /Kids [] /Count 0 >>");
    b_objeto(&b, off, 3,
             "<< /FunctionType 3 /Domain [0 1] /Functions [3 0 R] /Bounds [] /Encode [0 1] >>");
    b_objeto(&b, off, 4, "[/Separation /Tinta /DeviceGray 3 0 R]");
    inicio = b.n;
    b_texto(&b, "xref\n0 5\n");
    b_texto(&b, "0000000000 65535 f \n");
    for (i = 1; i < N_OBJ; i++) {
        n = snprintf(linea, sizeof linea, "%010zu 00000 n \n", off[i]);
        b_datos(&b, linea, (size_t)n);
    }
    n = snprintf(linea, sizeof linea,
                 "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);
    b_datos(&b, linea, (size_t)n);
    snprintf(ruta, sizeof ruta, "%s/anacleto_color_XXXXXX", dir);
    fd = mkstemp(ruta);
    comprueba(fd >= 0, "hay temporal para el PDF de la función cíclica");
    if (fd >= 0) {
        while (escrito < b.n) {
            ssize_t r = write(fd, b.p + escrito, b.n - escrito);
            if (r <= 0) break;
            escrito += (size_t)r;
        }
        close(fd);
        comprueba(escrito == b.n, "el PDF de la función cíclica se escribe entero");
        comprueba(pdf_abrir(ruta, &d) == A_OK && d != NULL, "abre el PDF de la función cíclica");
        unlink(ruta);
    }
    free(b.p);
    if (!d) return;
    cs = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "X"));
    comprueba(cs != NULL, "el espacio con función cíclica se crea");
    if (cs) {
        color_convertir(cs, medio, 1, rgb);
        // El ciclo se corta como una subfunción ausente: el tinte sale 0.
        comprueba(rgb[0] == 0 && rgb[1] == 0 && rgb[2] == 0,
                  "la función cíclica se corta en cero sin caer");
        color_espacio_libre(cs);
    }
    pdf_cerrar(d);
}

static int eval_func4_prueba(void *ctx, const PdfObj *funcion, int nin, const float *in,
                             int nout, float *out) {
    int i;
    (void)ctx;
    (void)funcion;
    if (nin == 1 && nout == 3) {
        // Mismo escalón que postscript_type4_stack_depth (/CS1):
        // x > 0.5 -> rojo (1, 0, 0); x <= 0.5 -> violeta (x, 0, 1).
        if (in[0] > 0.5f) {
            out[0] = 1.0f;
            out[1] = 0.0f;
            out[2] = 0.0f;
        } else {
            out[0] = in[0];
            out[1] = 0.0f;
            out[2] = 1.0f;
        }
        return 1;
    }
    if (nin == 9 && nout == 4) {
        out[0] = in[0];
        out[1] = 0.0f;
        out[2] = 0.0f;
        out[3] = 0.0f;
        return 1;
    }
    if (nin == 1 && nout == 9) {
        for (i = 0; i < 9; i++) out[i] = in[0];
        return 1;
    }
    return 0;
}

static void prueba_devicen_cero_dominio_y_func4(void) {
    enum { N_OBJ = 13 };
    static const uint8_t muestras[32] = {
        0x00, 0x00, 0x00, 0x00, 0xff, 0x33, 0xb8, 0x00,
        0x00, 0x00, 0x00, 0x00, 0xff, 0x33, 0xb8, 0x00,
        0x00, 0x00, 0x00, 0xff, 0xff, 0x33, 0xb8, 0xff,
        0x00, 0x00, 0x00, 0xff, 0xff, 0x33, 0xb8, 0xff,
    };
    static const uint8_t pal_stream[6] = {255, 0, 0, 0, 0, 255};
    size_t off[N_OBJ] = {0};
    Buf b = {0};
    char ruta[4096];
    char linea[128];
    const char *dir = getenv("TMPDIR");
    PdfDoc *d = NULL;
    size_t escrito = 0, inicio;
    int fd, i, n;
    if (!dir || !*dir) dir = ".";

    b_texto(&b, "%PDF-1.4\n");
    b_objeto(&b, off, 1,
             "<< /Type /Catalog /Pages 2 0 R /CS0 4 0 R /CS1 6 0 R /CS9 8 0 R "
             "/CS34 10 0 R /CSIdx 12 0 R >>");
    b_objeto(&b, off, 2, "<< /Type /Pages /Kids [] /Count 0 >>");
    // 3: FunctionType 0 con dominio [0 0] en la dimensión /None
    off[3] = b.n;
    b_texto(&b,
            "3 0 obj\n<< /FunctionType 0 /Domain [0 1 0 0 0 1] "
            "/Range [0 1 0 1 0 1 0 1] /Size [2 2 2] /BitsPerSample 8 /Length 32 >>\n"
            "stream\n");
    b_datos(&b, (const char *)muestras, sizeof muestras);
    b_texto(&b, "\nendstream\nendobj\n");
    b_objeto(&b, off, 4, "[/DeviceN [/Spot /None /Black] /DeviceCMYK 3 0 R]");
    // 5: FunctionType 4 discontinua en x = 0.5
    b_objeto(&b, off, 5,
             "<< /FunctionType 4 /Domain [0 1] /Range [0 1 0 1 0 1] /Length 2 >>\n"
             "stream\n{}\nendstream");
    b_objeto(&b, off, 6, "[/Separation /Spot1 /DeviceRGB 5 0 R]");
    // 7: FunctionType 4 con 9 entradas -> 4 salidas CMYK
    b_objeto(&b, off, 7,
             "<< /FunctionType 4 "
             "/Domain [0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1] "
             "/Range [0 1 0 1 0 1 0 1] /Length 2 >>\n"
             "stream\n{}\nendstream");
    b_objeto(&b, off, 8,
             "[/DeviceN [/C1 /C2 /C3 /C4 /C5 /C6 /C7 /C8 /C9] /DeviceCMYK 7 0 R]");
    // 9: FunctionType 3 que envuelve la FunctionType 4 (5 0 R)
    b_objeto(&b, off, 9,
             "<< /FunctionType 3 /Domain [0 1] /Functions [5 0 R] /Bounds [] /Encode [0 1] >>");
    b_objeto(&b, off, 10, "[/Separation /Stitched4 /DeviceRGB 9 0 R]");
    // 11-12: Indexed con paleta en flujo (comprueba liberación sin fugas)
    off[11] = b.n;
    b_texto(&b, "11 0 obj\n<< /Length 6 >>\nstream\n");
    b_datos(&b, (const char *)pal_stream, sizeof pal_stream);
    b_texto(&b, "\nendstream\nendobj\n");
    b_objeto(&b, off, 12, "[/Indexed /DeviceRGB 1 11 0 R]");

    inicio = b.n;
    b_texto(&b, "xref\n0 13\n0000000000 65535 f \n");
    for (i = 1; i < N_OBJ; i++) {
        n = snprintf(linea, sizeof linea, "%010zu 00000 n \n", off[i]);
        b_datos(&b, linea, (size_t)n);
    }
    n = snprintf(linea, sizeof linea,
                 "trailer\n<< /Size 13 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);
    b_datos(&b, linea, (size_t)n);
    snprintf(ruta, sizeof ruta, "%s/anacleto_color_dn_XXXXXX", dir);
    fd = mkstemp(ruta);
    comprueba(fd >= 0, "temporal para PDF DeviceN/Func4");
    if (fd >= 0) {
        while (escrito < b.n) {
            ssize_t r = write(fd, b.p + escrito, b.n - escrito);
            if (r <= 0) break;
            escrito += (size_t)r;
        }
        close(fd);
        comprueba(escrito == b.n, "escritura PDF DeviceN/Func4");
        comprueba(pdf_abrir(ruta, &d) == A_OK && d != NULL, "abre PDF DeviceN/Func4");
        unlink(ruta);
    }
    free(b.p);
    if (!d) return;

    color_funcion4(eval_func4_prueba, NULL);

    // 1. DeviceN con Domain [0 0] en /None: (0.5, 0, 0) -> CMYK(0.5, 0.1, 0.36, 0) -> SWOP RGB(129, 193, 166)
    {
        ColorEspacio *cs0 = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CS0"));
        const float spot_medio[3] = {0.5f, 0.0f, 0.0f};
        const float negro[3] = {0.0f, 0.0f, 1.0f};
        comprueba(cs0 != NULL && color_componentes(cs0) == 3, "DeviceN dominio cero se crea");
        if (cs0) {
            espera_rgb("DeviceN dominio [0 0] spot 0.5", cs0, spot_medio, 3, 129, 193, 166, 1);
            espera_rgb("DeviceN dominio [0 0] black 1.0", cs0, negro, 3, 35, 31, 32, 0);
            color_espacio_libre(cs0);
        }
    }

    // 2. Separation con FunctionType 4 discontinua en 0.5: tabla1 se desactiva y 0.5 da violeta.
    {
        ColorEspacio *cs1 = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CS1"));
        const float t25[1] = {0.25f};
        const float t50[1] = {0.5f};
        const float t75[1] = {0.75f};
        comprueba(cs1 != NULL, "Separation discontinua se crea");
        if (cs1) {
            comprueba(cs1->tabla1 == NULL, "Separation discontinua evita tabla1 cuantizada");
            espera_rgb("Separation discontinua 0.25", cs1, t25, 1, 64, 0, 255, 0);
            espera_rgb("Separation discontinua 0.50", cs1, t50, 1, 128, 0, 255, 0);
            espera_rgb("Separation discontinua 0.75", cs1, t75, 1, 255, 0, 0, 0);
            color_espacio_libre(cs1);
        }
    }

    // 3. DeviceN de 9 componentes con FunctionType 4 -> CMYK
    {
        ColorEspacio *cs9 = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CS9"));
        const float v9[9] = {0.6f, 0.6f, 0.6f, 0.6f, 0.6f, 0.6f, 0.6f, 0.6f, 0.6f};
        comprueba(cs9 != NULL && color_componentes(cs9) == 9, "DeviceN 9 componentes se crea");
        if (cs9) {
            espera_rgb("DeviceN 9 componentes cian 0.6", cs9, v9, 9, 102, 206, 245, 1);
            color_espacio_libre(cs9);
        }
    }

    // 4. FunctionType 3 envolviendo FunctionType 4 (no debe pedir COLOR_MAX salidas)
    {
        ColorEspacio *cs34 = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CS34"));
        const float t50[1] = {0.5f};
        comprueba(cs34 != NULL, "Separation Tipo 3 -> Tipo 4 se crea");
        if (cs34) {
            espera_rgb("Separation Tipo 3 -> Tipo 4 en 0.5", cs34, t50, 1, 128, 0, 255, 0);
            color_espacio_libre(cs34);
        }
    }

    // 5. Indexed con paleta en stream
    {
        ColorEspacio *csi = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CSIdx"));
        const float idx0[1] = {0.0f};
        const float idx1[1] = {1.0f};
        comprueba(csi != NULL, "Indexed con stream se crea");
        if (csi) {
            espera_rgb("Indexed stream 0", csi, idx0, 1, 255, 0, 0, 0);
            espera_rgb("Indexed stream 1", csi, idx1, 1, 0, 0, 255, 0);
            color_espacio_libre(csi);
        }
    }

    color_funcion4(NULL, NULL);
    pdf_cerrar(d);
}

static void prueba_funcion_trece(void) {
    // Función muestreada de 13 entradas con 2 muestras por eje (8192 entradas RGB).
    uint8_t muestras[8192 * 3];
    for (int idx = 0; idx < 8192; idx++) {
        int bits = 0;
        for (int b = 0; b < 13; b++) bits += (idx >> b) & 1;
        float t = (float)bits / 13.0f;
        muestras[idx * 3 + 0] = (uint8_t)(t * 255.0f + 0.5f);
        muestras[idx * 3 + 1] = (uint8_t)((1.0f - t) * 255.0f + 0.5f);
        muestras[idx * 3 + 2] = 0;
    }
    size_t off[6] = {0};
    Buf b = {0};
    char ruta[4096];
    char linea[128];
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = ".";

    b_texto(&b, "%PDF-1.4\n");
    b_objeto(&b, off, 1, "<< /Type /Catalog /Pages 2 0 R /CS13 4 0 R >>");
    b_objeto(&b, off, 2, "<< /Type /Pages /Kids [] /Count 0 >>");
    off[3] = b.n;
    b_texto(&b,
            "3 0 obj\n<< /FunctionType 0 "
            "/Domain [0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1] "
            "/Range [0 1 0 1 0 1] "
            "/Size [2 2 2 2 2 2 2 2 2 2 2 2 2] "
            "/BitsPerSample 8 /Length 24576 >>\nstream\n");
    b_datos(&b, (const char *)muestras, sizeof muestras);
    b_texto(&b, "\nendstream\nendobj\n");
    b_objeto(&b, off, 4,
             "[/DeviceN [/T0 /T1 /T2 /T3 /T4 /T5 /T6 /T7 /T8 /T9 /T10 /T11 /T12] "
             "/DeviceRGB 3 0 R]");
    size_t inicio = b.n;
    b_texto(&b, "xref\n0 5\n0000000000 65535 f \n");
    for (int i = 1; i <= 4; i++) {
        int n = snprintf(linea, sizeof linea, "%010zu 00000 n \n", off[i]);
        b_datos(&b, linea, (size_t)n);
    }
    int n = snprintf(linea, sizeof linea,
                     "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);
    b_datos(&b, linea, (size_t)n);
    snprintf(ruta, sizeof ruta, "%s/anacleto_color_f13_XXXXXX", dir);
    int fd = mkstemp(ruta);
    comprueba(fd >= 0, "temporal para PDF funcion_trece");
    if (fd >= 0) {
        size_t escrito = 0;
        while (escrito < b.n) {
            ssize_t r = write(fd, b.p + escrito, b.n - escrito);
            if (r <= 0) break;
            escrito += (size_t)r;
        }
        close(fd);
        PdfDoc *d = NULL;
        if (escrito == b.n && pdf_abrir(ruta, &d) == A_OK && d != NULL) {
            ColorEspacio *cs = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CS13"));
            comprueba(cs != NULL, "DeviceN 13 tintas se crea");
            if (cs) {
                float tintas[13];
                for (int i = 0; i < 13; i++) tintas[i] = 0.5f;
                // Todas las tintas a 0.5 -> media exacta 0.5 (128, 128, 0).
                espera_rgb("funcion_trece media 0.5", cs, tintas, 13, 128, 128, 0, 2);
                // 3 tintas en 1.0 y 10 en 0.0 -> media 3/13 (~59, ~196, 0).
                for (int i = 0; i < 13; i++) tintas[i] = (i < 3) ? 1.0f : 0.0f;
                espera_rgb("funcion_trece 3/13", cs, tintas, 13, 59, 196, 0, 2);
                // 1 tinta en 0.6 en la dim 12 (más allá de la 4ª) -> media 0.6/13 (~12, ~243, 0).
                for (int i = 0; i < 13; i++) tintas[i] = (i == 12) ? 0.6f : 0.0f;
                espera_rgb("funcion_trece dim 12", cs, tintas, 13, 12, 243, 0, 2);
                color_espacio_libre(cs);
            }
            pdf_cerrar(d);
        }
        unlink(ruta);
    }
    free(b.p);
}

static int eval_func4_cuarenta(void *ctx, const PdfObj *funcion, int nin, const float *in,
                              int nout, float *out) {
    (void)ctx;
    (void)funcion;
    if (nin == 40 && nout == 1 && in && out) {
        out[0] = in[0];
        return 1;
    }
    return 0;
}

// Abre un PDF mínimo escrito en `b` y deja el documento en *d. 1 si lo consiguió.
static int abrir_pdf_buf(Buf *b, PdfDoc **d, const char *que) {
    char ruta[4096];
    const char *dir = getenv("TMPDIR");
    size_t escrito = 0;
    int fd;
    if (!dir || !*dir) dir = ".";
    snprintf(ruta, sizeof ruta, "%s/anacleto_color_XXXXXX", dir);
    fd = mkstemp(ruta);
    comprueba(fd >= 0, que);
    if (fd < 0) return 0;
    while (escrito < b->n) {
        ssize_t r = write(fd, b->p + escrito, b->n - escrito);
        if (r <= 0) break;
        escrito += (size_t)r;
    }
    close(fd);
    comprueba(escrito == b->n, "el PDF de prueba se escribe entero");
    comprueba(pdf_abrir(ruta, d) == A_OK && *d != NULL, "abre el PDF de prueba");
    unlink(ruta);
    return *d != NULL;
}

static void cerrar_pdf_buf(Buf *b, size_t *off, int nobj) {
    char linea[128];
    size_t inicio = b->n;
    int i, n;
    n = snprintf(linea, sizeof linea, "xref\n0 %d\n0000000000 65535 f \n", nobj);
    b_datos(b, linea, (size_t)n);
    for (i = 1; i < nobj; i++) {
        n = snprintf(linea, sizeof linea, "%010zu 00000 n \n", off[i]);
        b_datos(b, linea, (size_t)n);
    }
    n = snprintf(linea, sizeof linea,
                 "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
                 nobj, inicio);
    b_datos(b, linea, (size_t)n);
}

static void prueba_devicen_cuarenta(void) {
    enum { N_OBJ = 5 };
    size_t off[N_OBJ] = {0};
    Buf b = {0};
    PdfDoc *d = NULL;
    char dominio[256];
    char cuerpo[384];
    char nombres[512];
    int i, n;
    float tintas[40];
    uint8_t rgb[3];

    n = 0;
    for (i = 0; i < 40; i++) n += snprintf(dominio + n, sizeof dominio - (size_t)n, "0 1 ");
    snprintf(cuerpo, sizeof cuerpo,
             "<< /FunctionType 4 /Domain [%s] /Range [0 1] /Length 2 >>\nstream\n{}\nendstream",
             dominio);
    n = 0;
    for (i = 0; i < 40; i++)
        n += snprintf(nombres + n, sizeof nombres - (size_t)n, "/A%d ", i);

    b_texto(&b, "%PDF-1.4\n");
    b_objeto(&b, off, 1, "<< /Type /Catalog /Pages 2 0 R /CS 4 0 R >>");
    b_objeto(&b, off, 2, "<< /Type /Pages /Kids [] /Count 0 >>");
    b_objeto(&b, off, 3, cuerpo);
    {
        char espacio[640];
        snprintf(espacio, sizeof espacio, "[/DeviceN [%s] /DeviceGray 3 0 R]", nombres);
        b_objeto(&b, off, 4, espacio);
    }
    cerrar_pdf_buf(&b, off, N_OBJ);
    if (!abrir_pdf_buf(&b, &d, "temporal para DeviceN 40")) {
        free(b.p);
        return;
    }
    free(b.p);
    color_funcion4(eval_func4_cuarenta, NULL);
    {
        ColorEspacio *cs = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CS"));
        comprueba(cs != NULL && color_componentes(cs) == 40, "DeviceN 40 tintas se crea");
        if (cs) {
            for (i = 0; i < 40; i++) tintas[i] = 0.0f;
            tintas[0] = 0.5f;
            color_convertir(cs, tintas, 40, rgb);
            comprueba(abs((int)rgb[0] - 128) <= 1 && rgb[0] == rgb[1] && rgb[1] == rgb[2],
                      "DeviceN 40 convierte sin desbordar");
            color_espacio_libre(cs);
        }
    }
    color_funcion4(NULL, NULL);
    pdf_cerrar(d);
}

static void prueba_funciones_cien(void) {
    enum { N_OBJ = 13, RAMAS = 100, NIVELES = 8 };
    size_t off[N_OBJ] = {0};
    Buf b = {0};
    PdfDoc *d = NULL;
    char *cuerpo;
    size_t cap = 16384;
    int nivel, i, n;
    const float medio[1] = {0.5f};
    uint8_t rgb[3];

    cuerpo = malloc(cap);
    comprueba(cuerpo != NULL, "reserva el cuerpo de la función cosida");
    if (!cuerpo) return;

    b_texto(&b, "%PDF-1.4\n");
    b_objeto(&b, off, 1, "<< /Type /Catalog /Pages 2 0 R /CS 12 0 R >>");
    b_objeto(&b, off, 2, "<< /Type /Pages /Kids [] /Count 0 >>");
    b_objeto(&b, off, 3, "<< /FunctionType 2 /Domain [0 1] /C0 [0.25] /C1 [0.25] /N 1 >>");
    for (nivel = 0; nivel < NIVELES; nivel++) {
        int hijo = 3 + nivel;
        n = snprintf(cuerpo, cap, "<< /FunctionType 3 /Domain [0 1] /Functions [");
        for (i = 0; i < RAMAS; i++)
            n += snprintf(cuerpo + n, cap - (size_t)n, "%d 0 R ", hijo);
        n += snprintf(cuerpo + n, cap - (size_t)n, "] /Bounds [");
        for (i = 1; i < RAMAS; i++)
            n += snprintf(cuerpo + n, cap - (size_t)n, "%.5f ", (double)i / RAMAS);
        n += snprintf(cuerpo + n, cap - (size_t)n, "] /Encode [");
        for (i = 0; i < RAMAS; i++)
            n += snprintf(cuerpo + n, cap - (size_t)n, "0 1 ");
        snprintf(cuerpo + n, cap - (size_t)n, "] >>");
        b_objeto(&b, off, 4 + nivel, cuerpo);
    }
    b_objeto(&b, off, 12, "[/Separation /T /DeviceGray 11 0 R]");
    cerrar_pdf_buf(&b, off, N_OBJ);
    free(cuerpo);
    if (!abrir_pdf_buf(&b, &d, "temporal para funciones cien")) {
        free(b.p);
        return;
    }
    free(b.p);
    {
        ColorEspacio *cs = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CS"));
        comprueba(cs != NULL, "el DAG de cien ramas se carga");
        if (cs) {
            color_convertir(cs, medio, 1, rgb);
            comprueba(abs((int)rgb[0] - 64) <= 1, "el DAG de cien ramas evalúa el tinte");
            color_espacio_libre(cs);
        }
    }
    pdf_cerrar(d);
}

static void prueba_funcion_por_canal(void) {
    enum { N_OBJ = 7 };
    size_t off[N_OBJ] = {0};
    Buf b = {0};
    PdfDoc *d = NULL;
    ColorFuncion fn = NULL;
    void *ctx = NULL;
    const float t[1] = {0.3f};
    float out[3] = {0, 0, 0};

    b_texto(&b, "%PDF-1.4\n");
    b_objeto(&b, off, 1, "<< /Type /Catalog /Pages 2 0 R /F 6 0 R >>");
    b_objeto(&b, off, 2, "<< /Type /Pages /Kids [] /Count 0 >>");
    b_objeto(&b, off, 3, "<< /FunctionType 2 /Domain [0 1] /C0 [1] /C1 [1] /N 1 >>");
    b_objeto(&b, off, 4, "<< /FunctionType 2 /Domain [0 1] /C0 [0] /C1 [0] /N 1 >>");
    b_objeto(&b, off, 5, "<< /FunctionType 2 /Domain [0 1] /C0 [0.5] /C1 [0.5] /N 1 >>");
    b_objeto(&b, off, 6, "[3 0 R 4 0 R 5 0 R]");
    cerrar_pdf_buf(&b, off, N_OBJ);
    if (!abrir_pdf_buf(&b, &d, "temporal para función por canal")) {
        free(b.p);
        return;
    }
    free(b.p);
    comprueba(color_funcion_cargar(d, pdf_dict_get(pdf_catalogo(d), "F"), &fn, &ctx) == 1,
              "carga un array de tres funciones de una salida");
    if (fn && ctx) {
        comprueba(fn(ctx, 1, t, 3, out) == 1, "evalúa el array por canal");
        comprueba(fabsf(out[0] - 1.0f) < 1e-5f && fabsf(out[1]) < 1e-5f &&
                      fabsf(out[2] - 0.5f) < 1e-5f,
                  "el array empaqueta las tres salidas");
        color_funcion_libre(ctx);
    }
    pdf_cerrar(d);
}

static void prueba_funcion_dieciseis(void) {
    // Función muestreada de 16 entradas con 2 muestras por eje (65536 entradas RGB).
    const size_t n_puntos = (size_t)1 << 16;
    const size_t len = n_puntos * 3;
    uint8_t *muestras = malloc(len);
    size_t off[6] = {0};
    Buf b = {0};
    PdfDoc *d = NULL;
    comprueba(muestras != NULL, "reserva muestras funcion_dieciseis");
    if (!muestras) return;
    for (size_t idx = 0; idx < n_puntos; idx++) {
        uint32_t s = (uint32_t)(idx * UINT32_C(2654435761));
        muestras[idx * 3 + 0] = (uint8_t)((s >> 24) & 0xffu);
        muestras[idx * 3 + 1] = (uint8_t)((s >> 16) & 0xffu);
        muestras[idx * 3 + 2] = (uint8_t)((s >> 8) & 0xffu);
    }

    b_texto(&b, "%PDF-1.4\n");
    b_objeto(&b, off, 1, "<< /Type /Catalog /Pages 2 0 R /CS16 4 0 R >>");
    b_objeto(&b, off, 2, "<< /Type /Pages /Kids [] /Count 0 >>");
    off[3] = b.n;
    b_texto(&b,
            "3 0 obj\n<< /FunctionType 0 "
            "/Domain [0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1] "
            "/Range [0 1 0 1 0 1] "
            "/Size [2 2 2 2 2 2 2 2 2 2 2 2 2 2 2 2] "
            "/BitsPerSample 8 /Length 196608 >>\nstream\n");
    b_datos(&b, (const char *)muestras, len);
    b_texto(&b, "\nendstream\nendobj\n");
    b_objeto(&b, off, 4,
             "[/DeviceN [/T0 /T1 /T2 /T3 /T4 /T5 /T6 /T7 /T8 /T9 /T10 /T11 /T12 /T13 /T14 /T15] "
             "/DeviceRGB 3 0 R]");
    cerrar_pdf_buf(&b, off, 5);
    if (abrir_pdf_buf(&b, &d, "temporal para funcion_dieciseis")) {
        ColorEspacio *cs = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CS16"));
        comprueba(cs != NULL, "DeviceN 16 tintas se crea");
        if (cs) {
            // Verifica que el plegado tensorial coincide con la suma multilineal
            // directa en varias entradas fraccionarias.
            for (int c = 0; c < 4; c++) {
                float tintas[16];
                float ref[3] = {0.0f, 0.0f, 0.0f};
                uint8_t esperado[3];
                for (int i = 0; i < 16; i++)
                    tintas[i] = (float)((c * 17 + i * 29 + 7) % 97) / 97.0f;
                for (size_t e = 0; e < n_puntos; e++) {
                    float peso = 1.0f;
                    for (int i = 0; i < 16; i++)
                        peso *= ((e >> i) & 1u) ? tintas[i] : (1.0f - tintas[i]);
                    for (int j = 0; j < 3; j++)
                        ref[j] += peso * ((float)muestras[e * 3 + (size_t)j] / 255.0f);
                }
                for (int j = 0; j < 3; j++) {
                    float v = ref[j] < 0.0f ? 0.0f : (ref[j] > 1.0f ? 1.0f : ref[j]);
                    esperado[j] = (uint8_t)(v * 255.0f + 0.5f);
                }
                espera_rgb("funcion_dieciseis exactitud", cs, tintas, 16,
                           esperado[0], esperado[1], esperado[2], 1);
            }
            // 20 000 llamadas ciclando 400 entradas distintas (prueba la caché).
            uint8_t ref_rgb[400][3];
            for (int k = 0; k < 20000; k++) {
                int idx = k % 400;
                float tintas[16];
                uint8_t rgb[3];
                for (int i = 0; i < 16; i++)
                    tintas[i] = (float)((idx * 31 + i * 13 + 3) % 101) / 101.0f;
                color_convertir(cs, tintas, 16, rgb);
                if (k < 400) {
                    memcpy(ref_rgb[idx], rgb, 3);
                } else {
                    comprueba(rgb_igual(rgb, ref_rgb[idx]),
                              "funcion_dieciseis caché devuelve el mismo RGB");
                }
            }
            color_espacio_libre(cs);
        }
        pdf_cerrar(d);
    }
    free(b.p);
    free(muestras);
}

static void prueba_color_por_defecto(void) {
    enum { N_OBJ = 8 };
    size_t off[N_OBJ] = {0};
    Buf b = {0};
    PdfDoc *d = NULL;

    b_texto(&b, "%PDF-1.4\n");
    b_objeto(&b, off, 1,
             "<< /Type /Catalog /Pages 2 0 R /DefRGB 3 0 R /Idx 4 0 R "
             "/Sep 6 0 R /BadGray 7 0 R >>");
    b_objeto(&b, off, 2, "<< /Type /Pages /Kids [] /Count 0 >>");
    b_objeto(&b, off, 3,
             "[/CalRGB << /WhitePoint [0.9505 1 1.089] /Gamma [2.2 2.2 2.2] >>]");
    b_objeto(&b, off, 4, "[/Indexed /DeviceRGB 1 <808080FF0000>]");
    b_objeto(&b, off, 5,
             "<< /FunctionType 2 /Domain [0 1] /C0 [0.5 0.5 0.5] /C1 [0.5 0.5 0.5] /N 1 >>");
    b_objeto(&b, off, 6, "[/Separation /X /DeviceRGB 5 0 R]");
    b_objeto(&b, off, 7, "/DeviceGray");
    cerrar_pdf_buf(&b, off, N_OBJ);
    if (!abrir_pdf_buf(&b, &d, "temporal para ColorPorDefecto")) {
        free(b.p);
        return;
    }
    free(b.p);

    const PdfObj *cat = pdf_catalogo(d);
    const PdfObj *def_rgb = pdf_dict_get(cat, "DefRGB");
    const PdfObj *idx = pdf_dict_get(cat, "Idx");
    const PdfObj *sep = pdf_dict_get(cat, "Sep");
    const PdfObj *bad_gray = pdf_dict_get(cat, "BadGray");
    ColorPorDefecto def = {NULL, def_rgb, NULL};
    ColorEspacio *ref = color_espacio(d, def_rgb);
    ColorEspacio *idx_def = color_espacio_con_defecto(d, idx, &def);
    ColorEspacio *idx_sin = color_espacio(d, idx);
    ColorEspacio *sep_def = color_espacio_con_defecto(d, sep, &def);
    ColorEspacio *sep_sin = color_espacio(d, sep);
    comprueba(ref != NULL && idx_def != NULL && idx_sin != NULL &&
                  sep_def != NULL && sep_sin != NULL,
              "crea espacios para ColorPorDefecto");
    if (ref && idx_def && idx_sin && sep_def && sep_sin) {
        const float cero[1] = {0.0f};
        const float medio[1] = {0.5f};
        const float g128[3] = {128.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f};
        const float g05[3] = {0.5f, 0.5f, 0.5f};
        uint8_t r_ref[3], r_def[3], r_sin[3];

        color_convertir(ref, g128, 3, r_ref);
        color_convertir(idx_def, cero, 1, r_def);
        color_convertir(idx_sin, cero, 1, r_sin);
        comprueba(rgb_igual(r_def, r_ref), "Indexed usa DefaultRGB");
        comprueba(!rgb_igual(r_def, r_sin), "Indexed con DefaultRGB difiere de DeviceRGB");

        color_convertir(ref, g05, 3, r_ref);
        color_convertir(sep_def, medio, 1, r_def);
        color_convertir(sep_sin, medio, 1, r_sin);
        comprueba(rgb_igual(r_def, r_ref), "Separation usa DefaultRGB");
        comprueba(!rgb_igual(r_def, r_sin), "Separation con DefaultRGB difiere de DeviceRGB");
    }
    color_espacio_libre(ref);
    color_espacio_libre(idx_def);
    color_espacio_libre(idx_sin);
    color_espacio_libre(sep_def);
    color_espacio_libre(sep_sin);

    // Fallback cuando DefaultRGB tiene número de componentes incompatible (1 != 3).
    {
        ColorPorDefecto def_mal = {NULL, bad_gray, NULL};
        ColorEspacio *idx_fb = color_espacio_con_defecto(d, idx, &def_mal);
        const float uno[1] = {1.0f};
        comprueba(idx_fb != NULL, "Indexed con DefaultRGB inválido hace fallback");
        if (idx_fb) {
            espera_rgb("Indexed fallback a DeviceRGB", idx_fb, uno, 1, 255, 0, 0, 0);
            color_espacio_libre(idx_fb);
        }
    }
    pdf_cerrar(d);
}

static int tinte_nueve_a_cmyk(void *ctx, int n_in, const float *in, int n_out, float *out) {
    (void)ctx;
    if (n_in != 9 || n_out != 4) return 0;
    for (int i = 0; i < 4; i++) out[i] = in[i];
    return 1;
}

static void prueba_devicen_nueve(void) {
    // Verifica que DeviceN con 9 salidas hacia DeviceCMYK conserva todas las
    // componentes sin truncar.
    const float entrada[9] = {0.87f, 0.0f, 0.0f, 0.0f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f};
    ColorEspacio *cs = color_devicen(color_cmyk(), 9, tinte_nueve_a_cmyk, NULL);
    comprueba(cs != NULL, "DeviceN 9 salidas se crea");
    comprueba(color_componentes(cs) == 9, "DeviceN 9 salidas conserva n=9");
    espera_rgb("DeviceN 9 -> CMYK SWOP v2", cs, entrada, 9, 33, 185, 241, 1);
    color_espacio_libre(cs);
}

static void prueba_costura_seis_mil(void) {
    enum { N_OBJ = 7, RAMAS = 6000 };
    size_t off[N_OBJ] = {0};
    Buf b = {0};
    PdfDoc *d = NULL;
    size_t cap = 262144;
    char *cuerpo = malloc(cap);
    comprueba(cuerpo != NULL, "costura_seis_mil: reserva cuerpo");
    if (!cuerpo) return;

    b_texto(&b, "%PDF-1.4\n");
    b_objeto(&b, off, 1, "<< /Type /Catalog /Pages 2 0 R /CS 6 0 R >>");
    b_objeto(&b, off, 2, "<< /Type /Pages /Kids [] /Count 0 >>");
    b_objeto(&b, off, 3, "<< /FunctionType 2 /Domain [0 1] /C0 [0.0] /C1 [0.0] /N 1 >>");
    b_objeto(&b, off, 4, "<< /FunctionType 2 /Domain [0 1] /C0 [1.0] /C1 [1.0] /N 1 >>");
    int n = snprintf(cuerpo, cap, "<< /FunctionType 3 /Domain [0 1] /Functions [");
    for (int i = 0; i < RAMAS; i++)
        n += snprintf(cuerpo + n, cap - (size_t)n, "%d 0 R ", i < RAMAS / 2 ? 3 : 4);
    n += snprintf(cuerpo + n, cap - (size_t)n, "] /Bounds [");
    for (int i = 1; i < RAMAS; i++)
        n += snprintf(cuerpo + n, cap - (size_t)n, "%.6f ", (double)i / RAMAS);
    n += snprintf(cuerpo + n, cap - (size_t)n, "] /Encode [");
    for (int i = 0; i < RAMAS; i++)
        n += snprintf(cuerpo + n, cap - (size_t)n, "0 1 ");
    snprintf(cuerpo + n, cap - (size_t)n, "] >>");
    b_objeto(&b, off, 5, cuerpo);
    b_objeto(&b, off, 6, "[/Separation /T /DeviceGray 5 0 R]");
    cerrar_pdf_buf(&b, off, N_OBJ);
    free(cuerpo);
    if (!abrir_pdf_buf(&b, &d, "temporal para costura seis mil")) {
        free(b.p);
        return;
    }
    free(b.p);
    ColorEspacio *cs = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CS"));
    comprueba(cs != NULL, "costura_seis_mil: se carga sin truncar en 1024");
    if (cs) {
        const float x0[1] = {0.1f};
        const float x1[1] = {0.9f};
        uint8_t rgb[3];
        color_convertir(cs, x0, 1, rgb);
        comprueba(rgb[0] <= 5, "costura_seis_mil: primera mitad usa subfunción 0 (tinte 0 -> negro)");
        color_convertir(cs, x1, 1, rgb);
        comprueba(rgb[0] >= 250, "costura_seis_mil: segunda mitad usa subfunción 1 (tinte 1 -> blanco)");
        color_espacio_libre(cs);
    }
    pdf_cerrar(d);
}

static void prueba_funciones_cosidas_color(void) {
    enum { M = 200, N = 4000, ROOT_FN = 7 + M, CS_OBJ = ROOT_FN + 1, N_OBJ = CS_OBJ + 1 };
    size_t off[N_OBJ] = {0};
    Buf b = {0};
    PdfDoc *d = NULL;
    char tmp[64];
    int i, n;
    size_t cap = 163840;
    char *cuerpo = malloc(cap);
    comprueba(cuerpo != NULL, "funciones_cosidas_color: reserva cuerpo");
    if (!cuerpo) return;

    b_texto(&b, "%PDF-1.4\n");
    n = snprintf(tmp, sizeof tmp, "<< /Type /Catalog /Pages 2 0 R /CS %d 0 R >>", CS_OBJ);
    (void)n;
    b_objeto(&b, off, 1, tmp);
    b_objeto(&b, off, 2, "<< /Type /Pages /Kids [] /Count 0 >>");
    n = 0;
    cuerpo[n++] = '[';
    for (i = 0; i < N; i++)
        n += snprintf(cuerpo + n, cap - (size_t)n, "%s", i == N - 1 ? "6 0 R" : "6 0 R ");
    cuerpo[n++] = ']';
    cuerpo[n] = '\0';
    b_objeto(&b, off, 3, cuerpo);
    n = 0;
    cuerpo[n++] = '[';
    for (i = 1; i < N; i++)
        n += snprintf(cuerpo + n, cap - (size_t)n, "%.6f%s", (double)i / N, i == N - 1 ? "" : " ");
    cuerpo[n++] = ']';
    cuerpo[n] = '\0';
    b_objeto(&b, off, 4, cuerpo);
    n = 0;
    cuerpo[n++] = '[';
    for (i = 0; i < N; i++)
        n += snprintf(cuerpo + n, cap - (size_t)n, "%s", i == N - 1 ? "0 1" : "0 1 ");
    cuerpo[n++] = ']';
    cuerpo[n] = '\0';
    b_objeto(&b, off, 5, cuerpo);
    b_objeto(&b, off, 6, "<< /FunctionType 2 /Domain [0 1] /C0 [0.4] /C1 [0.6] /N 1 >>");
    for (i = 0; i < M; i++)
        b_objeto(&b, off, 7 + i,
                 "<< /FunctionType 3 /Domain [0 1] /Functions 3 0 R /Bounds 4 0 R /Encode 5 0 R >>");
    n = snprintf(cuerpo, cap, "<< /FunctionType 3 /Domain [0 1] /Functions [");
    for (i = 0; i < M; i++)
        n += snprintf(cuerpo + n, cap - (size_t)n, "%d 0 R%s", 7 + i, i == M - 1 ? "" : " ");
    n += snprintf(cuerpo + n, cap - (size_t)n, "] /Bounds [");
    for (i = 1; i < M; i++)
        n += snprintf(cuerpo + n, cap - (size_t)n, "%.6f%s", (double)i / M, i == M - 1 ? "" : " ");
    n += snprintf(cuerpo + n, cap - (size_t)n, "] /Encode [");
    for (i = 0; i < M; i++)
        n += snprintf(cuerpo + n, cap - (size_t)n, "%s", i == M - 1 ? "0 1" : "0 1 ");
    snprintf(cuerpo + n, cap - (size_t)n, "] >>");
    b_objeto(&b, off, ROOT_FN, cuerpo);
    snprintf(tmp, sizeof tmp, "[/Separation /T /DeviceGray %d 0 R]", ROOT_FN);
    b_objeto(&b, off, CS_OBJ, tmp);
    cerrar_pdf_buf(&b, off, N_OBJ);
    free(cuerpo);
    if (!abrir_pdf_buf(&b, &d, "temporal para funciones cosidas color")) {
        free(b.p);
        return;
    }
    free(b.p);
    ColorEspacio *cs = color_espacio(d, pdf_dict_get(pdf_catalogo(d), "CS"));
    comprueba(cs != NULL, "funciones_cosidas_color: se carga");
    if (cs) {
        const float medio[1] = {0.5f};
        uint8_t rgb[3];
        color_convertir(cs, medio, 1, rgb);
        comprueba(rgb[0] >= 100 && rgb[0] <= 155 && rgb[0] == rgb[1] && rgb[1] == rgb[2],
                  "funciones_cosidas_color: evalúa tinte medio");
        color_espacio_libre(cs);
    }
    pdf_cerrar(d);
}

int main(void) {
    prueba_gray();
    prueba_rgb();
    prueba_cmyk();
    prueba_calgray();
    prueba_calrgb();
    prueba_lab();
    prueba_indexado();
    prueba_separation();
    prueba_devicen();
    prueba_iccbased();
    prueba_tabla_calgray();
    prueba_tabla_calrgb();
    prueba_adaptacion();
    prueba_lab_rango();
    prueba_indexado_hival_grande();
    prueba_indexado_hival_maximo();
    prueba_indexado_base_mas_ancha();
    prueba_iccbased_menos_componentes();
    prueba_componentes_que_faltan();
    prueba_sin_espacio();
    prueba_funcion_ciclica();
    prueba_devicen_cero_dominio_y_func4();
    prueba_funcion_trece();
    prueba_funcion_dieciseis();
    prueba_devicen_cuarenta();
    prueba_funciones_cien();
    prueba_funcion_por_canal();
    prueba_color_por_defecto();
    prueba_devicen_nueve();
    prueba_costura_seis_mil();
    prueba_funciones_cosidas_color();
    if (fallos == 0) {
        printf("color: %d comprobaciones, todo correcto\n", comprobaciones);
        return 0;
    }
    printf("color: %d fallo(s) en %d comprobaciones\n", fallos, comprobaciones);
    return 1;
}
