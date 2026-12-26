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
    espera_rgb("DeviceCMYK negro", cs, negro, 4, 0, 0, 0, 0);
    espera_rgb("DeviceCMYK rojo", cs, rojo, 4, 255, 0, 0, 0);
    espera_rgb("DeviceCMYK cian medio", cs, cian_medio, 4, 128, 255, 255, 0);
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
    espera_rgb("Separation 0.5", cs, medio, 1, 128, 128, 128, 1);
    espera_rgb("Separation 1", cs, uno, 1, 0, 0, 0, 1);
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
    espera_rgb("ICCBased N=4 gris", cs, gris, 4, 102, 77, 51, 0);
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
    if (fallos == 0) {
        printf("color: %d comprobaciones, todo correcto\n", comprobaciones);
        return 0;
    }
    printf("color: %d fallo(s) en %d comprobaciones\n", fallos, comprobaciones);
    return 1;
}
