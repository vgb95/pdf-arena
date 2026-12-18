// test_contenido.c: pruebas del intérprete de contenido con un dispositivo
// grabador que apunta lo que dibuja el intérprete.
//
// No abre ningún PDF: todo el contenido se pasa como bytes sueltos, así que
// solo hacen falta las cabeceras. Devuelve 0 si todo pasa.

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "contenido.h"

typedef struct {
    int fallos;

    int n_rellenar, n_trazar, n_recortar, n_texto, n_imagen, n_sombreado;
    int grupos_abiertos, grupos_max;

    int ultima_regla;
    Color ultimo_color;
    double ultima_opacidad;
    double ultimo_grosor;
    int ultimo_n_guion;
    double ultimo_guion[16];
    double ultima_fase;

    int ultimo_modo_render;
    double ultimo_tamano;
    char ultimo_texto[128];
    size_t ultimo_texto_n;
    Matriz ultima_matriz;
    Matriz textos[8];
    int n_textos;

    int ultimo_ancho, ultimo_alto, ultimos_componentes, ultimo_bpc;

    Segmento segmentos[256];
    int n_segmentos;
    Rect ultima_caja_ruta;

    size_t ultimo_clip_n;
    Rect ultimo_clip_caja;
} Grabador;

static void copia_ruta(Grabador *g, const RutaContenido *r) {
    size_t k = r->n < 256 ? r->n : 256;
    g->n_segmentos = (int)k;
    if (k) memcpy(g->segmentos, r->seg, k * sizeof(Segmento));
    g->ultima_caja_ruta = r->caja;
}

static void cb_rellenar(void *ctx, const RutaContenido *ruta, int regla, Color color,
                        double opacidad, const Clip *clip) {
    Grabador *g = (Grabador *)ctx;
    g->n_rellenar++;
    g->ultima_regla = regla;
    g->ultimo_color = color;
    g->ultima_opacidad = opacidad;
    copia_ruta(g, ruta);
    g->ultimo_clip_n = clip ? clip->n : 0;
    g->ultimo_clip_caja = clip ? clip->caja : rect_vacio();
}

static void cb_trazar(void *ctx, const RutaContenido *ruta, Color color, double opacidad,
                      double grosor, int extremo, int union_, double inglete,
                      const double *guion, int n_guion, double fase,
                      const Clip *clip) {
    Grabador *g = (Grabador *)ctx;
    (void)extremo;
    (void)union_;
    (void)inglete;
    (void)clip;
    g->n_trazar++;
    g->ultimo_color = color;
    g->ultima_opacidad = opacidad;
    g->ultimo_grosor = grosor;
    g->ultimo_n_guion = n_guion;
    for (int i = 0; i < n_guion && i < 16; i++) g->ultimo_guion[i] = guion[i];
    g->ultima_fase = fase;
    copia_ruta(g, ruta);
}

static void cb_recortar(void *ctx, const RutaContenido *ruta, int regla) {
    Grabador *g = (Grabador *)ctx;
    (void)ruta;
    g->n_recortar++;
    g->ultima_regla = regla;
}

static void cb_texto(void *ctx, const Texto *texto, const Clip *clip) {
    Grabador *g = (Grabador *)ctx;
    (void)clip;
    g->n_texto++;
    g->ultimo_tamano = texto->tamano;
    g->ultima_matriz = texto->matriz;
    g->ultimo_modo_render = texto->modo_render;
    g->ultimo_texto_n = texto->n < sizeof g->ultimo_texto - 1
                            ? texto->n
                            : sizeof g->ultimo_texto - 1;
    memcpy(g->ultimo_texto, texto->cadena, g->ultimo_texto_n);
    g->ultimo_texto[g->ultimo_texto_n] = 0;
    if (g->n_textos < 8) g->textos[g->n_textos++] = texto->matriz;
}

static void cb_imagen(void *ctx, const ImagenPintada *imagen, const Clip *clip) {
    Grabador *g = (Grabador *)ctx;
    (void)clip;
    g->n_imagen++;
    g->ultimo_ancho = imagen->ancho;
    g->ultimo_alto = imagen->alto;
    g->ultimos_componentes = imagen->componentes;
    g->ultimo_bpc = imagen->bpc;
}

static void cb_sombreado(void *ctx, const Sombreado *sombreado, const Clip *clip) {
    Grabador *g = (Grabador *)ctx;
    (void)sombreado;
    (void)clip;
    g->n_sombreado++;
}

static void cb_grupo_inicio(void *ctx, const Grupo *grupo) {
    Grabador *g = (Grabador *)ctx;
    (void)grupo;
    g->grupos_abiertos++;
    if (g->grupos_abiertos > g->grupos_max) g->grupos_max = g->grupos_abiertos;
}

static void cb_grupo_fin(void *ctx) {
    Grabador *g = (Grabador *)ctx;
    g->grupos_abiertos--;
}

static Dispositivo dispositivo_grabador(void) {
    Dispositivo d;
    memset(&d, 0, sizeof d);
    d.rellenar = cb_rellenar;
    d.trazar = cb_trazar;
    d.recortar = cb_recortar;
    d.texto = cb_texto;
    d.imagen = cb_imagen;
    d.sombreado = cb_sombreado;
    d.grupo_inicio = cb_grupo_inicio;
    d.grupo_fin = cb_grupo_fin;
    return d;
}

static int ejecuta(Grabador *g, const char *texto, const AjustesContenido *ajustes) {
    Dispositivo d = dispositivo_grabador();
    return (int)contenido_ejecutar_bytes(NULL, (const uint8_t *)texto, strlen(texto),
                                         NULL, &d, g, ajustes);
}

static int ejecuta_datos(Grabador *g, const uint8_t *datos, size_t n,
                         const AjustesContenido *ajustes) {
    Dispositivo d = dispositivo_grabador();
    return (int)contenido_ejecutar_bytes(NULL, datos, n, NULL, &d, g, ajustes);
}

static int fallos_totales;

static void comprueba(Grabador *g, int condicion, const char *nombre) {
    if (!condicion) {
        printf("FALLO: %s\n", nombre);
        g->fallos++;
        fallos_totales++;
    }
}

static int cerca(double a, double b) {
    return fabs(a - b) < 1e-6;
}

static void prueba_camino(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    int r = ejecuta(&g, "10 20 m 30 40 l h S", NULL);
    comprueba(&g, r == A_OK, "camino: estado");
    comprueba(&g, g.n_trazar == 1, "camino: un trazo");
    comprueba(&g, g.n_rellenar == 0, "camino: sin relleno");
    comprueba(&g, g.n_segmentos == 3, "camino: tres segmentos");
    comprueba(&g, g.segmentos[0].tipo == SEG_MOVER, "camino: mover");
    comprueba(&g, cerca(g.segmentos[0].p0.x, 10) && cerca(g.segmentos[0].p0.y, 20),
              "camino: punto del mover");
    comprueba(&g, g.segmentos[1].tipo == SEG_LINEA, "camino: linea");
    comprueba(&g, g.segmentos[2].tipo == SEG_CERRAR, "camino: cerrar");
    comprueba(&g, cerca(g.segmentos[2].p0.x, 10) && cerca(g.segmentos[2].p0.y, 20),
              "camino: cierre al inicio");
}

static void prueba_ctm(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "2 0 0 2 100 50 cm 0 0 m 10 0 l f", NULL);
    comprueba(&g, g.n_rellenar == 1, "ctm: un relleno");
    comprueba(&g, cerca(g.segmentos[0].p0.x, 100) && cerca(g.segmentos[0].p0.y, 50),
              "ctm: origen transformado");
    comprueba(&g, cerca(g.segmentos[1].p0.x, 120) && cerca(g.segmentos[1].p0.y, 50),
              "ctm: escala y traslación");
    ejecuta(&g, "q 1 0 0 1 5 5 cm Q 0 0 m f", NULL);
    comprueba(&g, cerca(g.segmentos[0].p0.x, 0) && cerca(g.segmentos[0].p0.y, 0),
              "ctm: Q restaura");
}

static void prueba_colores(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "1 0 0 rg 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 1) && cerca(g.ultimo_color.g, 0),
              "color: rg rojo");
    ejecuta(&g, "0.5 g 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 0.5) && cerca(g.ultimo_color.b, 0.5),
              "color: g gris");
    ejecuta(&g, "0 1 1 0 k 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 1) && cerca(g.ultimo_color.g, 0),
              "color: k a rojo");
    ejecuta(&g, "0 0 0 0.5 rg q 0 1 0 rg Q 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 0) && cerca(g.ultimo_color.g, 0),
              "color: Q restaura el relleno");
}

static void prueba_texto(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    int r = ejecuta(&g, "BT /F1 12 Tf 10 20 Td (Hola) Tj ET", NULL);
    comprueba(&g, r == A_OK, "texto: estado");
    comprueba(&g, g.n_texto == 1, "texto: una llamada");
    comprueba(&g, strcmp(g.ultimo_texto, "Hola") == 0, "texto: cadena");
    comprueba(&g, cerca(g.ultimo_tamano, 12), "texto: tamaño");
    comprueba(&g, cerca(g.ultima_matriz.a, 12) && cerca(g.ultima_matriz.d, 12),
              "texto: escala de la matriz");
    comprueba(&g, cerca(g.ultima_matriz.e, 10) && cerca(g.ultima_matriz.f, 20),
              "texto: posición de la matriz");
}

static void prueba_tj(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "BT /F1 10 Tf 0 0 Td [(AB) -1000 (C)] TJ ET", NULL);
    comprueba(&g, g.n_texto == 2, "TJ: dos cadenas");
    comprueba(&g, g.n_textos == 2, "TJ: dos matrices");
    comprueba(&g, cerca(g.textos[0].e, 0), "TJ: primera en el origen");
    comprueba(&g, cerca(g.textos[1].e, 20), "TJ: avance más ajuste");
}

static void prueba_cadenas(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "(a(b)c) Tj", NULL);
    comprueba(&g, strcmp(g.ultimo_texto, "a(b)c") == 0, "cadena: paréntesis anidados");
    ejecuta(&g, "(a\\(b\\)) Tj", NULL);
    comprueba(&g, strcmp(g.ultimo_texto, "a(b)") == 0, "cadena: escapes");
    ejecuta(&g, "<48 65 6C 6C 6F> Tj", NULL);
    comprueba(&g, strcmp(g.ultimo_texto, "Hello") == 0, "cadena: hexadecimal");
    ejecuta(&g, "<414> Tj", NULL);
    comprueba(&g, strcmp(g.ultimo_texto, "A@") == 0, "cadena: hexadecimal impar");
    ejecuta(&g, "(linea\\\nseguida) Tj", NULL);
    comprueba(&g, strcmp(g.ultimo_texto, "lineaseguida") == 0,
              "cadena: continuación de línea");
    ejecuta(&g, "(\\101\\102) Tj", NULL);
    comprueba(&g, strcmp(g.ultimo_texto, "AB") == 0, "cadena: octal");
}

static void prueba_imagen_inline(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    static const uint8_t datos[] =
        "BI /W 2 /H 2 /BPC 8 /CS /G ID \x01\x02\x03\x04 EI";
    int r = ejecuta_datos(&g, datos, sizeof datos - 1, NULL);
    comprueba(&g, r == A_OK, "inline: estado");
    comprueba(&g, g.n_imagen == 1, "inline: una imagen");
    comprueba(&g, g.ultimo_ancho == 2 && g.ultimo_alto == 2, "inline: tamaño");
    comprueba(&g, g.ultimos_componentes == 1, "inline: componentes");
    comprueba(&g, g.ultimo_bpc == 8, "inline: bits");
}

static void prueba_recorte(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "0 0 100 100 re W n 10 10 5 5 re f", NULL);
    comprueba(&g, g.n_recortar == 1, "recorte: aviso");
    comprueba(&g, g.n_rellenar == 1, "recorte: un relleno");
    comprueba(&g, g.ultimo_clip_n == 1, "recorte: un clip acumulado");
    comprueba(&g, cerca(g.ultimo_clip_caja.x0, 0) && cerca(g.ultimo_clip_caja.x1, 100) &&
                      cerca(g.ultimo_clip_caja.y0, 0) && cerca(g.ultimo_clip_caja.y1, 100),
              "recorte: caja del clip");
}

static void prueba_recorte_q(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    // El clip instalado dentro de q no puede sobrevivir a Q.
    ejecuta(&g, "q 0 0 10 10 re W n Q 0 0 m f", NULL);
    comprueba(&g, g.ultimo_clip_n == 0, "recorte: Q descarta el clip");
    comprueba(&g, g.ultimo_clip_caja.x0 == -INFINITY &&
                      g.ultimo_clip_caja.y0 == -INFINITY &&
                      g.ultimo_clip_caja.x1 == INFINITY &&
                      g.ultimo_clip_caja.y1 == INFINITY,
              "recorte: Q restaura la caja inicial");

    // Un W sin pintar tampoco: Q restaura el estado anterior.
    memset(&g, 0, sizeof g);
    ejecuta(&g, "q 0 0 10 10 re W Q 0 0 m f", NULL);
    comprueba(&g, g.n_recortar == 0, "recorte: W sin pintar no se aplica");
    comprueba(&g, g.ultimo_clip_n == 0, "recorte: W sin pintar no sobrevive a Q");

    // Pero un W anterior a la q sí vuelve al salir de ella.
    memset(&g, 0, sizeof g);
    ejecuta(&g, "0 0 10 10 re W q Q n 0 0 m f", NULL);
    comprueba(&g, g.n_recortar == 1, "recorte: q/Q conserva el W anterior");
    comprueba(&g, g.ultimo_clip_n == 1, "recorte: el W anterior sí se aplica");
}

static void prueba_recorte_anidado(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "0 0 100 100 re W n q 0 0 10 10 re W n Q 10 10 5 5 re f", NULL);
    comprueba(&g, g.ultimo_clip_n == 1, "recorte: Q interno conserva el clip externo");
    comprueba(&g, cerca(g.ultimo_clip_caja.x1, 100) && cerca(g.ultimo_clip_caja.y1, 100),
              "recorte: caja externa intacta tras el Q interno");
}

static void prueba_indexado(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    // hival negativo se acota a 0: el índice 0 sí puede leer la primera entrada.
    ejecuta(&g, "[/Indexed /DeviceRGB -1 <FF0000>] cs 0 sc 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 1) && cerca(g.ultimo_color.g, 0),
              "indexado: hival negativo se acota");
    // Un índice negativo no debe indexar la paleta (antes desbordaba el offset).
    ejecuta(&g, "[/Indexed /DeviceRGB -1 <FF0000>] cs -1 sc 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 0) && cerca(g.ultimo_color.g, 0) &&
                      cerca(g.ultimo_color.b, 0),
              "indexado: índice negativo no toca la paleta");
}

static void prueba_indexado_hival_alto(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    // Paleta de 257 entradas con la última en rojo: sin la cota de 255, el
    // índice 256 llegaría a leerla.
    static char texto[4096];
    static const char hex[] = "0123456789ABCDEF";
    size_t k = 0;
    const char *pre = "[/Indexed /DeviceRGB 256 <";
    memcpy(texto + k, pre, strlen(pre));
    k += strlen(pre);
    for (int i = 0; i < 257 * 3; i++) {
        unsigned v = i == 256 * 3 ? 0xFFu : 0u;
        texto[k++] = hex[v >> 4];
        texto[k++] = hex[v & 15];
    }
    const char *pos = ">] cs 256 sc 0 0 m f";
    memcpy(texto + k, pos, strlen(pos));
    k += strlen(pos);
    texto[k] = 0;
    int r = ejecuta(&g, texto, NULL);
    comprueba(&g, r == A_OK, "indexado: hival alto, estado");
    comprueba(&g, g.n_rellenar == 1, "indexado: hival alto, un relleno");
    comprueba(&g, cerca(g.ultimo_color.r, 0) && cerca(g.ultimo_color.g, 0),
              "indexado: hival 256 se acota a 255");
}

static void prueba_camino_reutiliza(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "0 0 m 10 0 l f 0 0 m 20 0 l f", NULL);
    comprueba(&g, g.n_rellenar == 2, "camino: dos rellenos");
    comprueba(&g, g.n_segmentos == 2, "camino: el segundo path empieza limpio");
    comprueba(&g, cerca(g.segmentos[1].p0.x, 20),
              "camino: el segundo path no hereda el primero");
}

static void prueba_q_sin_suelo(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    int r = ejecuta(&g, "Q Q 0 0 m f", NULL);
    comprueba(&g, r == A_OK, "Q: sin q no rompe");
    comprueba(&g, g.n_rellenar == 1, "Q: sin q sigue dibujando");
}

static void prueba_guion(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "[3 2] 1 d 0 0 m 10 0 l S", NULL);
    comprueba(&g, g.n_trazar == 1, "guion: un trazo");
    comprueba(&g, g.ultimo_n_guion == 2, "guion: dos tramos");
    comprueba(&g, cerca(g.ultimo_guion[0], 3) && cerca(g.ultimo_guion[1], 2),
              "guion: valores");
    comprueba(&g, cerca(g.ultima_fase, 1), "guion: fase");
}

static void prueba_grosor(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "5 w q 1 w Q 0 0 m 10 0 l S", NULL);
    comprueba(&g, cerca(g.ultimo_grosor, 5), "grosor: Q restaura");
}

static void prueba_reglas(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "0 0 10 10 re f", NULL);
    comprueba(&g, g.ultima_regla == REGLA_NO_CERO, "regla: f no cero");
    ejecuta(&g, "0 0 10 10 re f*", NULL);
    comprueba(&g, g.ultima_regla == REGLA_PAR, "regla: f* par");
    ejecuta(&g, "0 0 10 10 re W* n", NULL);
    comprueba(&g, g.ultima_regla == REGLA_PAR, "regla: W* par");
}

static void prueba_cierre_trazo(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "0 0 m 10 0 l s", NULL);
    comprueba(&g, g.n_trazar == 1, "s: un trazo");
    comprueba(&g, g.n_segmentos == 3, "s: cierra el camino");
    comprueba(&g, g.segmentos[2].tipo == SEG_CERRAR, "s: segmento de cierre");
}

static void prueba_comilla(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "BT /F1 10 Tf 14 TL 0 0 Td (A) Tj (B) ' ET", NULL);
    comprueba(&g, g.n_texto == 2, "comilla: dos cadenas");
    comprueba(&g, cerca(g.textos[0].e, 0), "comilla: primera");
    comprueba(&g, cerca(g.textos[1].e, 0) && cerca(g.textos[1].f, -14),
              "comilla: baja una línea");
}

static void prueba_comentarios(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g, "% comentario\n0 0 m f", NULL);
    comprueba(&g, g.n_rellenar == 1, "comentario: se ignora");
}

static void prueba_limite(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    AjustesContenido ajustes = {10, 0};
    int r = ejecuta(&g, "0 0 m 0 0 m 0 0 m 0 0 m 0 0 m 0 0 m 0 0 m", &ajustes);
    comprueba(&g, r == A_ERR_LIMITE, "límite: se corta");
}

static void prueba_vacia(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    int r = ejecuta(&g, "", NULL);
    comprueba(&g, r == A_OK, "vacía: estado");
    comprueba(&g, g.n_rellenar == 0 && g.n_trazar == 0 && g.n_texto == 0,
              "vacía: sin operaciones");
}

int main(void) {
    prueba_camino();
    prueba_ctm();
    prueba_colores();
    prueba_texto();
    prueba_tj();
    prueba_cadenas();
    prueba_imagen_inline();
    prueba_recorte();
    prueba_recorte_q();
    prueba_recorte_anidado();
    prueba_indexado();
    prueba_indexado_hival_alto();
    prueba_camino_reutiliza();
    prueba_q_sin_suelo();
    prueba_guion();
    prueba_grosor();
    prueba_reglas();
    prueba_cierre_trazo();
    prueba_comilla();
    prueba_comentarios();
    prueba_limite();
    prueba_vacia();
    printf("pruebas de contenido: %d fallos\n", fallos_totales);
    return fallos_totales ? 1 : 0;
}
