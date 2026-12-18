// Pruebas de los espacios de color y de la conversión a RGB.
//
// No necesitan pdf.h: usan los constructores directos de color.h. Cubren las
// conversiones conocidas de Gray, RGB, CMYK, CalGray, CalRGB, Lab, Indexed,
// ICCBased, Separation y DeviceN, y comprueban que la ruta rápida por píxel
// coincide con la general.
#include "color.h"

#include <stdio.h>
#include <stdlib.h>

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
    espera_rgb("CalGray 0.5", cs, medio, 1, 128, 128, 128, 1);
    espera_rgb("CalGray 1", cs, uno, 1, 255, 255, 255, 1);
    color_espacio_libre(cs);
}

static void prueba_calrgb(void) {
    const float d65[3] = {0.9505f, 1.0f, 1.089f};
    const float negro[3] = {0.0f, 0.0f, 0.0f};
    const float gamma[3] = {1.0f, 1.0f, 1.0f};
    const float matriz[9] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    const float medio[3] = {0.5f, 0.5f, 0.5f};
    const float blanco[3] = {1.0f, 1.0f, 1.0f};
    ColorEspacio *cs = color_calrgb(d65, negro, gamma, matriz);
    comprueba(color_componentes(cs) == 3, "CalRGB tiene 3 componentes");
    espera_rgb("CalRGB 0.5", cs, medio, 3, 128, 128, 128, 1);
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
    espera_rgb("Lab blanco", cs, blanco, 3, 255, 249, 184, 3);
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
    prueba_componentes_que_faltan();
    prueba_sin_espacio();
    if (fallos == 0) {
        printf("color: %d comprobaciones, todo correcto\n", comprobaciones);
        return 0;
    }
    printf("color: %d fallo(s) en %d comprobaciones\n", fallos, comprobaciones);
    return 1;
}
