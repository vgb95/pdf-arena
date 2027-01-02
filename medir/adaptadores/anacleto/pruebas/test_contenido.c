// test_contenido.c: pruebas del intérprete de contenido con un dispositivo
// grabador que apunta lo que dibuja el intérprete.
//
// Casi todo el contenido se pasa como bytes sueltos, así que solo hacen falta
// las cabeceras; la prueba del ExtGState necesita recursos de verdad y abre un
// PDF mínimo desde un temporal. Devuelve 0 si todo pasa.

#define _POSIX_C_SOURCE 200809L

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "contenido.h"

typedef struct {
    int fallos;

    int n_rellenar, n_trazar, n_recortar, n_texto, n_imagen, n_sombreado;
    int n_patron, n_trazar_patron;
    const PdfObj *ultimo_patron;
    Matriz ultima_matriz_patron;
    Color ultimo_color_base;
    int ultimo_sin_color;
    int grupos_abiertos, grupos_max;

    // Grupos recibidos, en orden: fusión y alfa.
    int n_grupos;
    char fusiones[8][32];
    double alfas[8];
    int aislados[8];
    int knockouts[8];
    int con_mascara[8];
    int n_ko_on, n_ko_off;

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
    int ultimo_con_mascara;
    size_t ultimo_n_datos;
    uint8_t ultimos_datos[32];
    int ultimo_n_filtros;
    char ultimos_filtros[4][32];
    Color ultimo_color_trazo;
    double ultimo_grosor_trazo, ultimo_interletra, ultimo_interpalabra, ultimo_escala_h;
    int ultimo_extremo_trazo, ultimo_union_trazo;
    double ultima_inglete_trazo;
    int ultimo_n_guion_trazo;
    double ultimo_guion_trazo[16];
    double ultima_fase_trazo;
    int ultimo_hay_heredado;
    Color ultimo_relleno_heredado, ultimo_trazo_heredado;
    double ultimo_grosor_heredado;

    Segmento segmentos[256];
    int n_segmentos;
    Rect ultima_caja_ruta;

    size_t ultimo_clip_n;
    Rect ultimo_clip_caja;

    // Clip de cada relleno, en orden: para ver lo que un Q restaura.
    size_t clips[16];
    Rect cajas_clip[16];
    int n_clips;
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
    if (g->n_clips < 16) {
        g->clips[g->n_clips] = clip ? clip->n : 0;
        g->cajas_clip[g->n_clips] = clip ? clip->caja : rect_vacio();
        g->n_clips++;
    }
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
    g->ultimo_color_trazo = texto->color_trazo;
    g->ultimo_grosor_trazo = texto->grosor_trazo;
    g->ultimo_extremo_trazo = texto->extremo_trazo;
    g->ultimo_union_trazo = texto->union_trazo;
    g->ultima_inglete_trazo = texto->inglete_trazo;
    g->ultimo_n_guion_trazo = texto->n_guion_trazo;
    g->ultima_fase_trazo = texto->fase_trazo;
    for (int i = 0; i < texto->n_guion_trazo && i < 16 && texto->guion_trazo; i++)
        g->ultimo_guion_trazo[i] = texto->guion_trazo[i];
    g->ultimo_interletra = texto->interletra;
    g->ultimo_interpalabra = texto->interpalabra;
    g->ultimo_escala_h = texto->escala_h;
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
    g->ultima_opacidad = imagen->opacidad;
    g->ultimo_ancho = imagen->ancho;
    g->ultimo_alto = imagen->alto;
    g->ultimos_componentes = imagen->componentes;
    g->ultimo_bpc = imagen->bpc;
    g->ultimo_con_mascara = imagen->con_mascara;
    g->ultimo_n_datos = imagen->n_datos;
    if (imagen->datos && imagen->n_datos > 0) {
        size_t cp = imagen->n_datos < sizeof g->ultimos_datos ? imagen->n_datos
                                                              : sizeof g->ultimos_datos;
        memcpy(g->ultimos_datos, imagen->datos, cp);
    }
    g->ultimo_n_filtros = imagen->n_filtros;
    for (int i = 0; i < imagen->n_filtros && i < 4; i++) {
        snprintf(g->ultimos_filtros[i], sizeof g->ultimos_filtros[0], "%s",
                 imagen->filtros[i] ? imagen->filtros[i] : "");
    }
}

static void cb_sombreado(void *ctx, const Sombreado *sombreado, const Clip *clip) {
    Grabador *g = (Grabador *)ctx;
    (void)sombreado;
    (void)clip;
    g->n_sombreado++;
}

static void cb_rellenar_patron(void *ctx, const RutaContenido *ruta, int regla,
                               const PatronRelleno *patron, const Clip *clip) {
    Grabador *g = (Grabador *)ctx;
    (void)ruta;
    (void)regla;
    (void)clip;
    g->n_patron++;
    g->ultimo_patron = patron ? patron->objeto : NULL;
    g->ultima_matriz_patron = patron ? patron->matriz : (Matriz){0, 0, 0, 0, 0, 0};
    g->ultimo_color_base = patron ? patron->color_base : (Color){0, 0, 0, 0};
    g->ultimo_sin_color = patron ? patron->sin_color : 0;
}

static void cb_trazar_patron(void *ctx, const RutaContenido *ruta,
                             const PatronRelleno *patron, double opacidad,
                             double grosor_u, int extremo, int union_,
                             double inglete, const double *guion_u, int n_guion,
                             double fase_u, Matriz ctm, const Clip *clip) {
    Grabador *g = (Grabador *)ctx;
    (void)ruta;
    (void)opacidad;
    (void)grosor_u;
    (void)extremo;
    (void)union_;
    (void)inglete;
    (void)guion_u;
    (void)n_guion;
    (void)fase_u;
    (void)ctm;
    (void)clip;
    g->n_trazar_patron++;
    g->ultimo_patron = patron ? patron->objeto : NULL;
    g->ultima_matriz_patron = patron ? patron->matriz : (Matriz){0, 0, 0, 0, 0, 0};
}

static void cb_grupo_inicio(void *ctx, const Grupo *grupo) {
    Grabador *g = (Grabador *)ctx;
    if (grupo && g->n_grupos < 8) {
        snprintf(g->fusiones[g->n_grupos], sizeof g->fusiones[0], "%s",
                 grupo->fusion ? grupo->fusion : "");
        g->alfas[g->n_grupos] = grupo->alfa;
        g->aislados[g->n_grupos] = grupo->aislado;
        g->knockouts[g->n_grupos] = grupo->knockout;
        g->con_mascara[g->n_grupos] = grupo->mascara != NULL;
        g->n_grupos++;
    }
    if (grupo) {
        g->ultimo_hay_heredado = grupo->hay_estado_heredado;
        g->ultimo_relleno_heredado = grupo->relleno_heredado;
        g->ultimo_trazo_heredado = grupo->trazo_heredado;
        g->ultimo_grosor_heredado = grupo->grosor_heredado;
    }
    g->grupos_abiertos++;
    if (g->grupos_abiertos > g->grupos_max) g->grupos_max = g->grupos_abiertos;
}

static void cb_grupo_fin(void *ctx) {
    Grabador *g = (Grabador *)ctx;
    g->grupos_abiertos--;
}

static void cb_grupo_knockout(void *ctx, int k) {
    Grabador *g = (Grabador *)ctx;
    if (k) g->n_ko_on++;
    else g->n_ko_off++;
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
    d.rellenar_patron = cb_rellenar_patron;
    d.trazar_patron = cb_trazar_patron;
    d.grupo_knockout = cb_grupo_knockout;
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
    comprueba(&g, fabs(g.ultimo_color.r - 0.929) < 1e-3 &&
                      fabs(g.ultimo_color.g - 0.110) < 1e-3 &&
                      fabs(g.ultimo_color.b - 0.141) < 1e-3,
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

static void prueba_texto_recorte(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    // Texto grande en modo 4: solo recorta. Dentro de la q el relleno lleva el
    // recorte del glifo; el Q lo descarta.
    int r = ejecuta(&g,
                    "q BT /F1 100 Tf 10 10 Td 4 Tr (W) Tj ET 0 0 200 200 re f Q "
                    "0 0 200 200 re f",
                    NULL);
    comprueba(&g, r == A_OK, "texto recorte: estado");
    comprueba(&g, g.n_rellenar == 2, "texto recorte: dos rellenos");
    comprueba(&g, g.n_clips == 2, "texto recorte: dos clips anotados");
    if (g.n_clips == 2) {
        Rect c = g.cajas_clip[0];
        comprueba(&g, g.clips[0] == 1, "texto recorte: el modo 4 recorta");
        comprueba(&g, !rect_vacio_p(c) && isfinite(c.x0) && isfinite(c.y0) &&
                          c.x0 >= 0 && c.x1 <= 200 && c.y0 >= -100 && c.y1 <= 200,
                  "texto recorte: caja del glifo en la zona del texto");
        comprueba(&g, g.clips[1] == 0, "texto recorte: Q descarta el recorte");
        comprueba(&g, g.cajas_clip[1].x0 == -INFINITY && g.cajas_clip[1].x1 == INFINITY,
                  "texto recorte: Q restaura la caja");
    }

    // Modo 0: el texto no recorta.
    memset(&g, 0, sizeof g);
    ejecuta(&g, "BT /F1 100 Tf 10 10 Td (W) Tj ET 0 0 200 200 re f", NULL);
    comprueba(&g, g.n_clips == 1 && g.clips[0] == 0,
              "texto recorte: el modo 0 no recorta");
}

static void prueba_indexado(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    // hival negativo se acota a 0: el índice 0 lee la primera entrada.
    ejecuta(&g, "[/Indexed /DeviceRGB -1 <FF0000>] cs 0 sc 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 1) && cerca(g.ultimo_color.g, 0),
              "indexado: hival negativo se acota");
    // ISO 32000-1 §8.6.6.3: índice negativo se acota a 0 (primera entrada).
    ejecuta(&g, "[/Indexed /DeviceRGB -1 <FF0000>] cs -1 sc 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 1) && cerca(g.ultimo_color.g, 0) &&
                      cerca(g.ultimo_color.b, 0),
              "indexado: índice negativo se acota a 0");
    // ISO 32000-1 §8.6.6.3: índice por encima de hival se acota a hival.
    ejecuta(&g, "[/Indexed /DeviceRGB 2 <FF000000FF000000FF>] cs 17 sc 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 0) && cerca(g.ultimo_color.g, 0) &&
                      cerca(g.ultimo_color.b, 1),
              "indexado: índice > hival se acota a hival");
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

// ------------------------------------------------------------------ ExtGState

// El /BM y el /ca del ExtGState solo pueden llegar al dispositivo por
// grupo_inicio, y para probarlo hacen falta recursos con PdfObj de verdad: se
// arma un PDF mínimo en un temporal y se abre con pdf_abrir, como en
// test_dispositivo.

typedef struct {
    char datos[131072];
    size_t n;
} Salida;

static void salida_texto(Salida *s, const char *formato, ...) {
    va_list ap;
    va_start(ap, formato);
    int r = vsnprintf(s->datos + s->n, sizeof s->datos - s->n, formato, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= sizeof s->datos - s->n) {
        s->n = sizeof s->datos;  // marca de desbordamiento
        return;
    }
    s->n += (size_t)r;
}

// Objetos: 1 catálogo, 2 árbol de páginas, 3 página, 4 contenido, 5 recursos,
// 6 ExtGState con /BM /Hue, /ca 0.8 y /SMask, 7 ExtGState con /BM en array,
// /ca 0.5 y /SMask /None, 8 ExtGState neutro, 9 sombreado y 10 formulario /G.
static void escribe_pdf_extgstate(Salida *s, size_t *off) {
    salida_texto(s, "%%PDF-1.7\n");
    off[1] = s->n;
    salida_texto(s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s->n;
    salida_texto(s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s->n;
    salida_texto(s, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                    "/Resources 5 0 R /Contents 4 0 R >>\nendobj\n");
    static const char contenido[] = "/GB gs /Sh1 sh /GS2 gs /Sh1 sh /GS3 gs /Sh1 sh";
    off[4] = s->n;
    salida_texto(s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof contenido - 1, contenido);
    off[5] = s->n;
    salida_texto(s, "5 0 obj\n<< /ExtGState << /GB 6 0 R /GS2 7 0 R /GS3 8 0 R >> "
                    "/Shading << /Sh1 9 0 R >> >>\nendobj\n");
    off[6] = s->n;
    salida_texto(s, "6 0 obj\n<< /Type /ExtGState /BM /Hue /ca 0.8 "
                    "/SMask << /S /Luminosity /G 10 0 R >> >>\nendobj\n");
    off[7] = s->n;
    salida_texto(s, "7 0 obj\n<< /Type /ExtGState /BM [/Hue] /ca 0.5 "
                    "/SMask /None >>\nendobj\n");
    off[8] = s->n;
    salida_texto(s, "8 0 obj\n<< /Type /ExtGState /BM /Normal /ca 1 >>\nendobj\n");
    off[9] = s->n;
    salida_texto(s, "9 0 obj\n<< /ShadingType 2 /ColorSpace /DeviceRGB "
                    "/Coords [0 0 100 0] /Extend [true true] >>\nendobj\n");
    static const char mascara[] = "0.5 g 0 0 100 100 re f";
    off[10] = s->n;
    salida_texto(s, "10 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                    "/Group << /S /Transparency /CS /DeviceGray >> /Resources << >> "
                    "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof mascara - 1, mascara);
    size_t inicio = s->n;
    salida_texto(s, "xref\n0 11\n0000000000 65535 f \n");
    for (int i = 1; i <= 10; i++) salida_texto(s, "%010zu 00000 n \n", off[i]);
    salida_texto(s, "trailer\n<< /Size 11 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
                 inicio);
}

// Escribe la salida en un temporal y devuelve su ruta (0 si falla).
static int salida_temporal(const Salida *s, char *ruta, size_t cap) {
    if (s->n >= sizeof s->datos) return 0;
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = ".";
    int escrito = snprintf(ruta, cap, "%s/anacleto_contenido_XXXXXX", dir);
    if (escrito < 0 || (size_t)escrito >= cap) return 0;
    int fd = mkstemp(ruta);
    if (fd < 0) return 0;
    size_t puesto = 0;
    while (puesto < s->n) {
        ssize_t r = write(fd, s->datos + puesto, s->n - puesto);
        if (r <= 0) {
            close(fd);
            unlink(ruta);
            return 0;
        }
        puesto += (size_t)r;
    }
    if (close(fd) != 0) {
        unlink(ruta);
        return 0;
    }
    return 1;
}

static void prueba_extgstate_grupo(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[11] = {0};
    escribe_pdf_extgstate(&s, off);
    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "extgstate: no se pudo escribir el PDF temporal");
    if (!listo) return;

    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);  // el mmap sigue vivo
    comprueba(&g, e == A_OK && doc != NULL, "extgstate: abre el PDF mínimo");
    if (!doc) return;
    PdfPagina *pagina = pdf_pagina(doc, 1);
    comprueba(&g, pagina != NULL, "extgstate: página 1");
    if (pagina) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pagina, &d, &g);
        comprueba(&g, e == A_OK, "extgstate: ejecuta el contenido");
        comprueba(&g, g.n_sombreado == 3, "extgstate: tres sombreados");
        comprueba(&g, g.n_grupos == 2, "extgstate: dos grupos (máscara y sombreado)");
        comprueba(&g, g.grupos_max == 1, "extgstate: los grupos no se solapan");
        comprueba(&g, g.grupos_abiertos == 0, "extgstate: no queda ningún grupo abierto");
        if (g.n_grupos >= 1) {
            comprueba(&g, strcmp(g.fusiones[0], "Hue") == 0,
                      "extgstate: el /BM de la máscara llega al grupo");
            comprueba(&g, cerca(g.alfas[0], 0.8),
                      "extgstate: el /ca de la máscara llega al grupo");
        }
        if (g.n_grupos >= 2) {
            comprueba(&g, strcmp(g.fusiones[1], "Hue") == 0,
                      "extgstate: el /BM en array llega al grupo del sombreado");
            comprueba(&g, cerca(g.alfas[1], 0.5),
                      "extgstate: el /ca llega al grupo del sombreado");
        }
        pdf_pagina_libre(pagina);
    }
    pdf_cerrar(doc);
}

// ------------------------------------------------------------------ patrón

// PDF mínimo con un patrón de mosaico /P1 (/Matrix [1 0 0 1 10 20]). El
// contenido, con una CTM de escala 2:
//   /Pattern cs /P1 scn ... re f                              (coloreado)
//   [/Pattern /DeviceRGB] cs 0 1 0 /P1 scn ... re f           (no coloreado)
//   0 0 1 rg ... re f                                         (vuelve el plano)
static void escribe_pdf_patron(Salida *s, size_t *off) {
    salida_texto(s, "%%PDF-1.7\n");
    off[1] = s->n;
    salida_texto(s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s->n;
    salida_texto(s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s->n;
    salida_texto(s, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                    "/Resources 5 0 R /Contents 4 0 R >>\nendobj\n");
    static const char contenido[] =
        "2 0 0 2 0 0 cm /Pattern cs /P1 scn 0 0 100 100 re f "
        "[/Pattern /DeviceRGB] cs 0 1 0 /P1 scn 0 0 100 100 re f "
        "0 0 1 rg 0 0 100 100 re f";
    off[4] = s->n;
    salida_texto(s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof contenido - 1, contenido);
    off[5] = s->n;
    salida_texto(s, "5 0 obj\n<< /Pattern << /P1 6 0 R >> >>\nendobj\n");
    static const char celda[] = "1 0 0 rg 0 0 10 10 re f";
    off[6] = s->n;
    salida_texto(s, "6 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 "
                    "/TilingType 1 /BBox [0 0 10 10] /XStep 10 /YStep 10 "
                    "/Matrix [1 0 0 1 10 20] /Resources << >> /Length %zu >>\n"
                    "stream\n%s\nendstream\nendobj\n",
                 sizeof celda - 1, celda);
    size_t inicio = s->n;
    salida_texto(s, "xref\n0 7\n0000000000 65535 f \n");
    for (int i = 1; i <= 6; i++) salida_texto(s, "%010zu 00000 n \n", off[i]);
    salida_texto(s, "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
                 inicio);
}

static void prueba_patron(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[7] = {0};
    escribe_pdf_patron(&s, off);
    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "patron: no se pudo escribir el PDF temporal");
    if (!listo) return;

    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);  // el mmap sigue vivo
    comprueba(&g, e == A_OK && doc != NULL, "patron: abre el PDF mínimo");
    if (!doc) return;
    PdfPagina *pagina = pdf_pagina(doc, 1);
    comprueba(&g, pagina != NULL, "patron: página 1");
    if (pagina) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pagina, &d, &g);
        comprueba(&g, e == A_OK, "patron: ejecuta el contenido");
        // Dos rellenos con patrón (coloreado y no coloreado) y uno plano: el
        // patrón no cae al relleno liso y el rg posterior sí vuelve a él.
        comprueba(&g, g.n_patron == 2, "patron: dos rellenos con patrón");
        comprueba(&g, g.n_rellenar == 1, "patron: el rg final rellena plano");
        comprueba(&g, g.ultimo_patron != NULL &&
                          pdf_tipo(g.ultimo_patron) == PDF_STREAM,
                  "patron: llega el objeto del patrón");
        // ISO 32000-1 §8.7.2: /Matrix [1 0 0 1 10 20] no se multiplica por la
        // CTM vigente (escala 2), sino por la CTM inicial del marco (identidad).
        comprueba(&g, cerca(g.ultima_matriz_patron.a, 1) &&
                          cerca(g.ultima_matriz_patron.d, 1) &&
                          cerca(g.ultima_matriz_patron.e, 10) &&
                          cerca(g.ultima_matriz_patron.f, 20),
                  "patron: matriz del diccionario por la CTM inicial del marco");
        comprueba(&g, g.ultimo_sin_color == 1, "patron: el segundo es no coloreado");
        comprueba(&g, cerca(g.ultimo_color_base.r, 0) &&
                          cerca(g.ultimo_color_base.g, 1) &&
                          cerca(g.ultimo_color_base.b, 0),
                  "patron: componentes de la base consumidos como color");
        pdf_pagina_libre(pagina);
    }
    pdf_cerrar(doc);
}

static void prueba_curva_recta_y_guion(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    // Bézier rectas con c, v e y colapsan a SEG_LINEA.
    int r = ejecuta(&g, "0 0 m 0 0 10 0 10 0 c 15 0 20 0 v 25 0 30 0 y S", NULL);
    comprueba(&g, r == A_OK, "curva recta: estado");
    comprueba(&g, g.n_segmentos == 4, "curva recta: cuatro segmentos");
    comprueba(&g, g.segmentos[1].tipo == SEG_LINEA &&
                      g.segmentos[2].tipo == SEG_LINEA &&
                      g.segmentos[3].tipo == SEG_LINEA,
              "curva recta: c/v/y colineales emiten SEG_LINEA");

    // Una curva auténtica (cuarto de círculo) se conserva como SEG_CURVA.
    memset(&g, 0, sizeof g);
    r = ejecuta(&g, "0 0 m 0 5.5228 4.4772 10 10 10 c S", NULL);
    comprueba(&g, r == A_OK && g.n_segmentos == 2 && g.segmentos[1].tipo == SEG_CURVA,
              "curva real: se mantiene como SEG_CURVA");

    // Guiones y recorte W n funcionan en secuencia y en el camino paralelo.
    memset(&g, 0, sizeof g);
    r = ejecuta(&g, "[3 2] 1 d 0 0 m 10 0 l S [] 0 d 0 0 10 10 re W n 0 0 5 5 re f", NULL);
    comprueba(&g, r == A_OK && g.n_trazar == 1 && g.n_recortar == 1 && g.n_rellenar == 1,
              "guion y recorte: ejecuta d, [] d y W n");
}

static void prueba_color_inicial_y_patron_cs(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    // Indexed sin sc -> entrada 0 (rojo).
    ejecuta(&g, "0 1 0 rg [/Indexed /DeviceRGB 1 <FF00000000FF>] cs 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 1) && cerca(g.ultimo_color.g, 0),
              "color_inicial: Indexed toma entrada 0");
    // DeviceCMYK sin sc -> 0,0,0,1 (negro SWOP v2).
    ejecuta(&g, "1 1 1 rg /DeviceCMYK cs 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 0.137f) && cerca(g.ultimo_color.g, 0.122f) &&
                      cerca(g.ultimo_color.b, 0.125f),
              "color_inicial: DeviceCMYK inicia en negro");
    // DeviceRGB sin sc -> 0,0,0 y limpia hay_patron_r.
    memset(&g, 0, sizeof g);
    ejecuta(&g, "1 0 0 rg /Pattern cs /P scn /DeviceRGB cs 0 0 m f", NULL);
    comprueba(&g, g.n_patron == 0 && g.n_rellenar == 1 &&
                      cerca(g.ultimo_color.r, 0) && cerca(g.ultimo_color.g, 0) &&
                      cerca(g.ultimo_color.b, 0),
              "color_inicial: cs no-Pattern limpia hay_patron_r");
    // Separation sin scn -> tinte 1.0 (aquí, inline sin color_cache -> 1).
    memset(&g, 0, sizeof g);
    ejecuta(&g, "0 0 0 rg [/Separation /Tinta /DeviceRGB] cs 0 0 m f", NULL);
    comprueba(&g, cerca(g.ultimo_color.r, 1) && cerca(g.ultimo_color.g, 1) &&
                      cerca(g.ultimo_color.b, 1),
              "color_inicial: Separation inicia en 1.0");
}

static void prueba_recorte_solapado_y_patron_texto(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    int r = ejecuta(&g,
                    "q BT 7 Tr /F1 100 Tf 0 0 Td (A) Tj 50 0 Td (A) Tj ET "
                    "0 0 200 200 re f Q",
                    NULL);
    comprueba(&g, r == A_OK, "recorte_solapado: estado");
    comprueba(&g, g.n_recortar == 1, "recorte_solapado: un solo recorte en ET");
    comprueba(&g, g.n_clips == 1 && g.clips[0] == 1,
              "recorte_solapado: el relleno recibe un clip unido");

    // Texto con patrón de relleno (Tr 0) llama a rellenar_patron y no a texto.
    memset(&g, 0, sizeof g);
    r = ejecuta(&g, "0.5 0.5 0.5 rg /Pattern cs /P scn BT /F1 100 Tf 0 0 Td (A) Tj ET",
                NULL);
    comprueba(&g, r == A_OK, "texto_patron: estado");
    comprueba(&g, g.n_patron == 1 && g.n_texto == 0,
              "texto_patron: Tr 0 usa rellenar_patron");

    // Tr 2 con patrón rellena con patrón y traza con modo_render = 1.
    memset(&g, 0, sizeof g);
    r = ejecuta(&g, "0.5 0.5 0.5 rg /Pattern cs /P scn BT /F1 100 Tf 2 Tr 0 0 Td (A) Tj ET",
                NULL);
    comprueba(&g, r == A_OK && g.n_patron == 1 && g.n_texto == 1 &&
                      g.ultimo_modo_render == 1,
              "texto_patron: Tr 2 rellena con patrón y traza");
}

static void prueba_pdf_iso_wave1c(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[32] = {0};
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R "
                     "/OCProperties << /OCGs [10 0 R 11 0 R] /D << /ON [10 0 R] /OFF [11 0 R] >> >> >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                     "/Resources 5 0 R /Contents 4 0 R >>\nendobj\n");
    // 1) bm_lista: /A=[/Inventado /Multiply], /B=[/Compatible /Multiply], /C=[/Foo /Bar]
    // 2) smask_solape: /SM gs f f -> 2 grupos separados con máscara
    // 3) relleno_trazo: /CA50 gs re B -> grupo knockout no aislado + callback
    // 4) ocmd: /AnyOn visible, /AllOn oculto, /VE_V visible, /VE_H oculto
    // 5) capa_xobject: /FmOff y /ImOff con /OC apuntando a OCG OFF no dibujan
    // 6) vertical_tj: /FV con /Identity-V desplaza -3000 en Y (+600 con Tf=200)
    // 7) form sin /Resources heredando color vs form autocontenido grande
    static const char cont[] =
        "/A gs 0 0 10 10 re f "
        "/B gs 0 0 10 10 re f "
        "/C gs 0 0 10 10 re f "
        "q /SM gs 0 0 10 10 re f 5 5 10 10 re f Q "
        "q /CA50 gs 0 0 10 10 re B Q "
        "/OC /P_AnyOn BDC 0 0 1 1 re f EMC "
        "/OC /P_AllOn BDC 0 0 1 1 re f EMC "
        "/OC /P_VEV BDC 0 0 1 1 re f EMC "
        "/OC /P_VEH BDC 0 0 1 1 re f EMC "
        "/FmOff Do /ImOff Do "
        "BT /FV 200 Tf 100 -224 Td [<0001> -3000 <0001>] TJ ET";
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    off[5] = s.n;
    salida_texto(&s, "5 0 obj\n<< /ExtGState << /A 6 0 R /B 7 0 R /C 8 0 R /SM 9 0 R /CA50 16 0 R >> "
                     "/Properties << /P_AnyOn 12 0 R /P_AllOn 13 0 R /P_VEV 14 0 R /P_VEH 15 0 R >> "
                     "/XObject << /FmOff 18 0 R /ImOff 19 0 R >> "
                     "/Font << /FV 20 0 R >> >>\nendobj\n");
    off[6] = s.n;
    salida_texto(&s, "6 0 obj\n<< /Type /ExtGState /BM [/Inventado /Multiply] >>\nendobj\n");
    off[7] = s.n;
    salida_texto(&s, "7 0 obj\n<< /Type /ExtGState /BM [/Compatible /Multiply] >>\nendobj\n");
    off[8] = s.n;
    salida_texto(&s, "8 0 obj\n<< /Type /ExtGState /BM [/Foo /Bar] >>\nendobj\n");
    off[9] = s.n;
    salida_texto(&s, "9 0 obj\n<< /Type /ExtGState /SMask << /S /Luminosity /G 17 0 R >> >>\nendobj\n");
    off[10] = s.n;
    salida_texto(&s, "10 0 obj\n<< /Type /OCG /Name (ON) >>\nendobj\n");
    off[11] = s.n;
    salida_texto(&s, "11 0 obj\n<< /Type /OCG /Name (OFF) >>\nendobj\n");
    off[12] = s.n;
    salida_texto(&s, "12 0 obj\n<< /Type /OCMD /OCGs [10 0 R 11 0 R] /P /AnyOn >>\nendobj\n");
    off[13] = s.n;
    salida_texto(&s, "13 0 obj\n<< /Type /OCMD /OCGs [10 0 R 11 0 R] /P /AllOn >>\nendobj\n");
    off[14] = s.n;
    salida_texto(&s, "14 0 obj\n<< /Type /OCMD /VE [/And 10 0 R [/Not 11 0 R] [/Desconocido 11 0 R]] >>\nendobj\n");
    off[15] = s.n;
    salida_texto(&s, "15 0 obj\n<< /Type /OCMD /VE [/Or 11 0 R [/And 10 0 R 11 0 R]] >>\nendobj\n");
    off[16] = s.n;
    salida_texto(&s, "16 0 obj\n<< /Type /ExtGState /ca 0.5 /CA 0.4 >>\nendobj\n");
    static const char mstr[] = "0.5 g 0 0 100 100 re f";
    off[17] = s.n;
    salida_texto(&s, "17 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                     "/Resources << >> /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof mstr - 1, mstr);
    static const char fmoff[] = "1 0 0 rg 0 0 100 100 re f";
    off[18] = s.n;
    salida_texto(&s, "18 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                     "/OC 11 0 R /Resources << >> /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof fmoff - 1, fmoff);
    off[19] = s.n;
    salida_texto(&s, "19 0 obj\n<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
                     "/BitsPerComponent 8 /ColorSpace /DeviceRGB /OC 11 0 R /Length 3 >>\n"
                     "stream\nabc\nendstream\nendobj\n");
    off[20] = s.n;
    salida_texto(&s, "20 0 obj\n<< /Type /Font /Subtype /Type0 /BaseFont /Caja "
                     "/Encoding /Identity-V /DescendantFonts [21 0 R] >>\nendobj\n");
    off[21] = s.n;
    salida_texto(&s, "21 0 obj\n<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Caja "
                     "/DW 1000 /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> >>\nendobj\n");
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 22\n0000000000 65535 f \n");
    for (int i = 1; i <= 21; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 22 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
                 inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "iso_wave1c: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "iso_wave1c: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    comprueba(&g, pag != NULL, "iso_wave1c: pagina 1");
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK, "iso_wave1c: ejecutar");
        // Grupos: [0]=Multiply (/A), [1]=SMask fill1, [2]=SMask fill2, [3]=KO B
        // (/B y /C son Normal -> no abren grupo).
        comprueba(&g, g.n_grupos == 4, "bm_lista+smask_solape+ko: 4 grupos");
        if (g.n_grupos == 4) {
            comprueba(&g, strcmp(g.fusiones[0], "Multiply") == 0,
                      "bm_lista: salta /Inventado y toma /Multiply");
            comprueba(&g, g.con_mascara[1] == 1 && g.con_mascara[2] == 1,
                      "smask_solape: cada relleno abre su propio grupo con máscara");
            comprueba(&g, g.knockouts[3] == 1 && g.aislados[3] == 0,
                      "relleno_trazo: B con transparencia abre knockout no aislado");
        }
        comprueba(&g, g.n_ko_on == 1 && g.n_ko_off == 1,
                  "relleno_trazo: grupo_knockout emparejado 1/0");
        // Rellenos: 3 (A,B,C) + 2 (SM) + 1 (B) + 2 (P_AnyOn, P_VEV) = 8.
        comprueba(&g, g.n_rellenar == 8, "ocmd+capa_xobject: solo OCMD/XObjects visibles dibujan");
        comprueba(&g, g.n_imagen == 0, "capa_xobject: imagen con /OC OFF se omite");
        // vertical_tj: primer glifo en y=-224, avance wy=-200 y ajuste -3000 (+600) -> y=176.
        comprueba(&g, g.n_textos == 2 && cerca(g.textos[0].f, -224) &&
                          cerca(g.textos[1].f, 176),
                  "vertical_tj: ajuste -3000 y avance wy=-200 en Identity-V dejan Y en 176");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_form_cache_pureza(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[10] = {0};
    // Form 6: sin /Resources, >= 256 bytes, autocontenido (rg + re f repetido) -> CACHEABLE
    // Form 7: sin /Resources, >= 256 bytes, hereda color (solo re f) -> NO cacheable
    char puro[1024], impuro[1024];
    size_t np = 0, ni = 0;
    for (int i = 0; i < 20; i++) {
        int wp = snprintf(puro + np, sizeof puro - np, "0.2 0.3 0.4 rg %d 0 5 5 re f ", i * 6);
        int wi = snprintf(impuro + ni, sizeof impuro - ni, "%d 0 5 5 re f ", i * 6);
        if (wp > 0 && (size_t)wp < sizeof puro - np) np += (size_t)wp;
        if (wi > 0 && (size_t)wi < sizeof impuro - ni) ni += (size_t)wi;
    }
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                     "/Resources 5 0 R /Contents 4 0 R >>\nendobj\n");
    static const char cont[] = "q /Puro Do Q q /Impuro Do Q";
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    off[5] = s.n;
    salida_texto(&s, "5 0 obj\n<< /XObject << /Puro 6 0 R /Impuro 7 0 R >> >>\nendobj\n");
    off[6] = s.n;
    salida_texto(&s, "6 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                     "/Length %zu >>\nstream\n%s\nendstream\nendobj\n", np, puro);
    off[7] = s.n;
    salida_texto(&s, "7 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                     "/Length %zu >>\nstream\n%s\nendstream\nendobj\n", ni, impuro);
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 8\n0000000000 65535 f \n");
    for (int i = 1; i <= 7; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 8 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
                 inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "form_cache: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "form_cache: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK, "form_cache: ejecutar");
        comprueba(&g, g.n_grupos == 1 && g.aislados[0] == 1,
                  "form_cache: solo el Form autocontenido se ofrece como grupo aislado");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_wt25b(void) {
    // 1. Texto propaga estado de trazo y espaciado (Tc/Tw/Tz).
    Grabador g;
    memset(&g, 0, sizeof g);
    ejecuta(&g,
            "1 0 0 rg 0 1 0 RG 3.5 w 1 J 2 j 7 M "
            "BT /F1 20 Tf 1 Tr 1.5 Tc 2.5 Tw 120 Tz (AB) Tj ET",
            NULL);
    comprueba(&g, g.n_texto == 1, "wt25b: texto");
    comprueba(&g, fabs(g.ultimo_color_trazo.g - 1.0) < 1e-4 && g.ultimo_color_trazo.r < 1e-4,
              "wt25b: color_trazo");
    comprueba(&g, fabs(g.ultimo_grosor_trazo - 3.5) < 1e-6, "wt25b: grosor_trazo");
    comprueba(&g, g.ultimo_extremo_trazo == 1 && g.ultimo_union_trazo == 2,
              "wt25b: extremo/union");
    comprueba(&g, fabs(g.ultima_inglete_trazo - 7.0) < 1e-6, "wt25b: inglete");
    comprueba(&g, fabs(g.ultimo_interletra - 1.5) < 1e-6 &&
                  fabs(g.ultimo_interpalabra - 2.5) < 1e-6 &&
                  fabs(g.ultimo_escala_h - 1.2) < 1e-6,
              "wt25b: Tc/Tw/Tz");

    // 2. Imagen inline con array de filtros /F [/A85 /Fl].
    Grabador gi;
    memset(&gi, 0, sizeof gi);
    ejecuta(&gi, "BI /W 2 /H 2 /CS /RGB /BPC 8 /F [/A85 /Fl] ID abcdef EI", NULL);
    comprueba(&gi, gi.n_imagen == 1 && gi.ultimo_n_filtros == 2 &&
                   strcmp(gi.ultimos_filtros[0], "A85") == 0 &&
                   strcmp(gi.ultimos_filtros[1], "Fl") == 0,
              "wt25b: inline filter array");
}

static void prueba_v060_contenido(void) {
    // 1. Imagen inline /IM true sin blanco antes de EI y con byte NUL (issue9655_reduced, issue4436r).
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        static const uint8_t d1[] = "BI /W 8 /H 1 /BPC 1 /IM true /D [1 0]\rID \x00" "EI";
        int r = ejecuta_datos(&g, d1, sizeof d1 - 1, NULL);
        comprueba(&g, r == A_OK && g.n_imagen == 1, "inline /IM sin espacio antes de EI");
        comprueba(&g, g.ultimo_con_mascara == 1 && g.ultimo_bpc == 1 &&
                          g.ultimos_componentes == 1 && g.ultimo_n_datos == 1 &&
                          g.ultimos_datos[0] == 0x00,
                  "inline /IM conserva byte 0x00");

        memset(&g, 0, sizeof g);
        static const uint8_t d2[] = "BI /W 8 /H 1 /BPC 1 /IM true ID \xAA" "EI Q";
        r = ejecuta_datos(&g, d2, sizeof d2 - 1, NULL);
        comprueba(&g, r == A_OK && g.n_imagen == 1 && g.ultimo_n_datos == 1 &&
                          g.ultimos_datos[0] == 0xAA,
                  "inline /IM sin espacio antes de EI (0xAA)");
    }

    // 2. Type 3 con 3 Tr (invisible con avance), d1 sin color, y /DefaultRGB (CalRGB).
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        Salida s;
        memset(&s, 0, sizeof s);
        size_t off[12] = {0};
        salida_texto(&s, "%%PDF-1.7\n");
        off[1] = s.n;
        salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = s.n;
        salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = s.n;
        salida_texto(&s,
                     "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 400] "
                     "/Resources 5 0 R /Contents 4 0 R >>\nendobj\n");
        // 1) BT /T3 10 Tf 0 0 Td 3 Tr (AA) Tj 0 Tr (A) Tj ET:
        //    ISO 32000-1 §9.3.6: los CharProcs de Type 3 ignoran Tr y se dibujan los
        //    3 glifos 'A'; además avanzan 2 * (500 * 0.001 * 10) = 10 -> el tercer 'A'
        //    dibuja su rectángulo [0..100] escalado a 0.01 en x = 10..11.
        // 2) Además el CharProc empieza con d1 y hace "1 1 1 rg" que debe ignorarse:
        //    el relleno conserva el color previo rojo (1, 0, 0).
        // 3) 0.5 0.5 0.5 rg con /DefaultRGB CalRGB Gamma [2.2 2.2 2.2] sustituye DeviceRGB.
        static const char cont[] =
            "1 0 0 rg BT /T3 10 Tf 0 0 Td 3 Tr (AA) Tj 0 Tr (A) Tj ET "
            "0.5 0.5 0.5 rg 0 0 10 10 re f";
        off[4] = s.n;
        salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cont - 1, cont);
        off[5] = s.n;
        salida_texto(&s,
                     "5 0 obj\n<< /Font << /T3 6 0 R >> "
                     "/ColorSpace << /DefaultRGB 8 0 R >> >>\nendobj\n");
        off[6] = s.n;
        salida_texto(&s,
                     "6 0 obj\n<< /Type /Font /Subtype /Type3 "
                     "/FontMatrix [0.001 0 0 0.001 0 0] /FirstChar 65 /LastChar 65 "
                     "/Encoding << /Type /Encoding /Differences [65 /A] >> "
                     "/CharProcs << /A 7 0 R >> >>\nendobj\n");
        static const char cp_a[] = "500 0 0 0 100 100 d1 1 1 1 rg 0 0 100 100 re f";
        off[7] = s.n;
        salida_texto(&s, "7 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cp_a - 1, cp_a);
        off[8] = s.n;
        salida_texto(&s,
                     "8 0 obj\n[/CalRGB << /WhitePoint [0.9505 1 1.089] "
                     "/Gamma [4.0 4.0 4.0] "
                     "/Matrix [0.4124 0.2126 0.0193 0.3576 0.7152 0.1192 0.1805 0.0722 0.9505] >>]\nendobj\n");
        size_t inicio = s.n;
        salida_texto(&s, "xref\n0 9\n0000000000 65535 f \n");
        for (int i = 1; i <= 8; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
        salida_texto(&s, "trailer\n<< /Size 9 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
                     inicio);

        char ruta[4096];
        int listo = salida_temporal(&s, ruta, sizeof ruta);
        comprueba(&g, listo, "v060: pdf temporal");
        if (!listo) return;
        PdfDoc *doc = NULL;
        AEstado e = pdf_abrir(ruta, &doc);
        unlink(ruta);
        comprueba(&g, e == A_OK && doc != NULL, "v060: abrir pdf");
        if (!doc) return;
        PdfPagina *pag = pdf_pagina(doc, 1);
        if (pag) {
            Dispositivo d = dispositivo_grabador();
            e = contenido_ejecutar(doc, pag, &d, &g);
            comprueba(&g, e == A_OK, "v060: ejecutar");
            // ISO 32000-1 §9.3.6: 3 Tr oculta Type 3 -> 0 glifos ocultos + 1 'A' visible + 1 rect final = 2.
            comprueba(&g, g.n_rellenar == 2, "type3 3Tr: 1 glifo visible + rect final");
            // /DefaultRGB con Gamma 4.0 lleva 0.5 lineal a 0.0625 -> ~0.278 sRGB (sin DefaultRGB sería 0.5).
            comprueba(&g, g.ultimo_color.r > 0.15f && g.ultimo_color.r < 0.38f,
                      "DefaultRGB: convierte color via CalRGB");
            pdf_pagina_libre(pag);
        }
        pdf_cerrar(doc);
    }

    // 3. Verifica avance exacto de Type 3 en 3 Tr sin /Widths (solo d1) y color conservado tras d1.
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        Salida s;
        memset(&s, 0, sizeof s);
        size_t off[10] = {0};
        salida_texto(&s, "%%PDF-1.7\n");
        off[1] = s.n;
        salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = s.n;
        salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = s.n;
        salida_texto(&s,
                     "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 400] "
                     "/Resources << /Font << /T3 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        static const char cont[] = "0.2 0.8 0.1 rg BT /T3 10 Tf 0 0 Td 3 Tr (AA) Tj 0 Tr (A) Tj ET";
        off[4] = s.n;
        salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cont - 1, cont);
        off[5] = s.n;
        salida_texto(&s,
                     "5 0 obj\n<< /Type /Font /Subtype /Type3 "
                     "/FontMatrix [0.001 0 0 0.001 0 0] "
                     "/Encoding << /Type /Encoding /Differences [65 /A] >> "
                     "/CharProcs << /A 6 0 R >> >>\nendobj\n");
        static const char cp_a[] = "500 0 0 0 100 100 d1 1 1 1 rg 0 0 100 100 re f";
        off[6] = s.n;
        salida_texto(&s, "6 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cp_a - 1, cp_a);
        size_t inicio = s.n;
        salida_texto(&s, "xref\n0 7\n0000000000 65535 f \n");
        for (int i = 1; i <= 6; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
        salida_texto(&s, "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
                     inicio);

        char ruta[4096];
        int listo = salida_temporal(&s, ruta, sizeof ruta);
        comprueba(&g, listo, "v060_t3: pdf temporal");
        if (!listo) return;
        PdfDoc *doc = NULL;
        AEstado e = pdf_abrir(ruta, &doc);
        unlink(ruta);
        comprueba(&g, e == A_OK && doc != NULL, "v060_t3: abrir pdf");
        if (!doc) return;
        PdfPagina *pag = pdf_pagina(doc, 1);
        if (pag) {
            Dispositivo d = dispositivo_grabador();
            e = contenido_ejecutar(doc, pag, &d, &g);
            // ISO 32000-1 §9.3.6: 3 Tr oculta los 2 primeros 'A' manteniendo su avance -> solo 1 'A' visible.
            comprueba(&g, e == A_OK && g.n_rellenar == 1, "v060_t3: 1 glifo visible tras 3 Tr");
            comprueba(&g, cerca(g.ultima_caja_ruta.x0, 10.0) &&
                              cerca(g.ultima_caja_ruta.x1, 11.0),
                      "v060_t3: avance 3 Tr por d1 = 10.0");
            comprueba(&g, fabs(g.ultimo_color.r - 0.2) < 1e-4 &&
                              fabs(g.ultimo_color.g - 0.8) < 1e-4,
                      "v060_t3: d1 ignora 1 1 1 rg interno");
            pdf_pagina_libre(pag);
        }
        pdf_cerrar(doc);
    }
}

static void prueba_inline_ei_v070(void) {
    // Imagen inline sin comprimir con ' EI ' dentro de los datos y paleta /I.
    Grabador g;
    memset(&g, 0, sizeof g);
    static const uint8_t d1[] =
        "BI /W 2 /H 4 /BPC 8 /CS [/I /RGB 0 <FF0000>] ID "
        "\x00\x00 EI \x00\x00\nEI Q";
    int r = ejecuta_datos(&g, d1, sizeof d1 - 1, NULL);
    comprueba(&g, r == A_OK && g.n_imagen == 1 && g.ultimo_n_datos == 8,
              "inline_ei sin comprimir n_datos=8");
    comprueba(&g, g.ultimos_componentes == 1, "inline_ei indexada comp=1");

    // Imagen inline /RL con ' EI ' dentro del payload literal.
    memset(&g, 0, sizeof g);
    static const uint8_t d2[] =
        "BI /W 2 /H 4 /BPC 8 /CS /G /F /RL ID "
        "\x07\x10\x20 EI \x30\x40\x80\nEI Q";
    r = ejecuta_datos(&g, d2, sizeof d2 - 1, NULL);
    comprueba(&g, r == A_OK && g.n_imagen == 1 && g.ultimo_n_datos == 10,
              "inline_ei RL n_datos=10");
}

static void prueba_std14_tj_v070(void) {
    // Fuente estándar 14 (/Helvetica) sin /Widths: TJ debe avanzar con anchos
    // AFM (i=222, no 500) -> tras 'i' a 10 pt, 'W' arranca en x=2.22.
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[6] = {0};
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                 "/Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
    static const char cont[] = "BT /F1 10 Tf [(i) 0 (W)] TJ ET";
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    off[5] = s.n;
    salida_texto(&s,
                 "5 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n");
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 6\n0000000000 65535 f \n");
    for (int i = 1; i <= 5; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "std14_tj: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "std14_tj: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_texto == 2 && fabs(g.ultima_matriz.e - 2.22) < 1e-4,
                  "std14_tj: avance AFM de Helvetica 'i' = 2.22");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_recortes_duplicados_v070(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    char buf[8192];
    size_t pos = 0;
    static const char paso[] =
        "q 250 0 m 500 0 500 500 250 500 c 0 500 0 0 250 0 c W n\n";
    for (int i = 0; i < 64; i++) {
        memcpy(buf + pos, paso, sizeof paso - 1);
        pos += sizeof paso - 1;
    }
    static const char mid[] = "0 0 5 5 re f\n";
    memcpy(buf + pos, mid, sizeof mid - 1);
    pos += sizeof mid - 1;
    for (int i = 0; i < 64; i++) {
        buf[pos++] = 'Q';
        buf[pos++] = ' ';
    }
    memcpy(buf + pos, mid, sizeof mid - 1);
    pos += sizeof mid - 1;
    int r = ejecuta_datos(&g, (const uint8_t *)buf, pos, NULL);
    comprueba(&g, r == A_OK && g.n_rellenar == 2,
              "recortes_dup: 2 rellenos ejecutados");
    comprueba(&g, g.n_clips >= 2 && g.clips[0] == 1 && g.clips[1] == 0,
              "recortes_dup: clips dedup 1 luego 0");
}

static void prueba_q_setenta_mil(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    const size_t n_q = 70000;
    size_t cap = n_q * 4 + 128;
    char *buf = (char *)malloc(cap);
    comprueba(&g, buf != NULL, "q_70k: malloc");
    if (!buf) return;
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, cap - pos, "0 1 0 rg ");
    for (size_t i = 0; i < n_q; i++) {
        buf[pos++] = 'q';
        buf[pos++] = ' ';
    }
    pos += (size_t)snprintf(buf + pos, cap - pos, "0 0 1 rg Q 0 0 10 10 re f ");
    for (size_t i = 0; i + 1 < n_q; i++) {
        buf[pos++] = 'Q';
        buf[pos++] = ' ';
    }
    int r = ejecuta_datos(&g, (const uint8_t *)buf, pos, NULL);
    free(buf);
    comprueba(&g, r == A_OK && g.n_rellenar == 1, "q_70k: ejecuta ok y rellena");
    comprueba(&g, fabs(g.ultimo_color.g - 1.0) < 1e-4 && fabs(g.ultimo_color.b) < 1e-4,
              "q_70k: color vuelve tras 70000 q/Q");
}

static void prueba_type3_modo_3(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[8];
    memset(off, 0, sizeof off);
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                 "/Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
    static const char cont[] = "1 0 0 rg BT 3 Tr /F1 20 Tf (A) Tj ET";
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    off[5] = s.n;
    salida_texto(&s,
                 "5 0 obj\n<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] "
                 "/FontMatrix [0.001 0 0 0.001 0 0] /CharProcs << /A 6 0 R >> "
                 "/Encoding << /Type /Encoding /Differences [65 /A] >> "
                 "/FirstChar 65 /LastChar 65 /Widths [1000] >>\nendobj\n");
    static const char cp[] = "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f";
    off[6] = s.n;
    salida_texto(&s, "6 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cp - 1, cp);
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 7\n0000000000 65535 f \n");
    for (int i = 1; i <= 6; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "type3_modo3: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "type3_modo3: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_rellenar == 0,
                  "type3_modo3: Type3 oculta su CharProc bajo 3 Tr");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_inline_con_nombre(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[6];
    memset(off, 0, sizeof off);
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                 "/Resources << /ColorSpace << /Mio /DeviceRGB >> >> "
                 "/Contents 4 0 R >>\nendobj\n");
    static const char cont[] = "BI /W 2 /H 1 /BPC 8 /CS /Mio ID abcdef EI";
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 5\n0000000000 65535 f \n");
    for (int i = 1; i <= 4; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "inline_nombre: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "inline_nombre: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_imagen == 1 && g.ultimos_componentes == 3 &&
                          g.ultimo_n_datos == 6,
                  "inline_nombre: resuelve /CS /Mio a 3 componentes");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_devicen_cuarenta(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[7];
    memset(off, 0, sizeof off);
    const int n_tintas = 40;
    char nombres[512];
    char dominio[512];
    char pops[512];
    char vals[512];
    size_t pn = 0, pd = 0, pp = 0, pv = 0;
    for (int i = 0; i < n_tintas; i++) {
        pn += (size_t)snprintf(nombres + pn, sizeof nombres - pn, "/A%d ", i);
        pd += (size_t)snprintf(dominio + pd, sizeof dominio - pd, "0 1 ");
        if (i + 1 < n_tintas)
            pp += (size_t)snprintf(pops + pp, sizeof pops - pp, "pop ");
        pv += (size_t)snprintf(vals + pv, sizeof vals - pv, ".3 ");
    }
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                 "/Resources << /ColorSpace << /C [/DeviceN [%s] /DeviceGray 5 0 R] >> >> "
                 "/Contents 4 0 R >>\nendobj\n",
                 nombres);
    char cont[1024];
    int nc = snprintf(cont, sizeof cont, "/C cs %sscn 0 0 100 100 re f", vals);
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %d >>\nstream\n%s\nendstream\nendobj\n",
                 nc, cont);
    char func[1024];
    int nf = snprintf(func, sizeof func, "{ %s}", pops);
    off[5] = s.n;
    salida_texto(&s,
                 "5 0 obj\n<< /FunctionType 4 /Domain [%s] /Range [0 1] /Length %d >>\n"
                 "stream\n%s\nendstream\nendobj\n",
                 dominio, nf, func);
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 6\n0000000000 65535 f \n");
    for (int i = 1; i <= 5; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "devicen_40: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "devicen_40: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_rellenar == 1,
                  "devicen_40: 40 tintas sin desbordamiento");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_forms_trescientos_y_dag(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida *s = (Salida *)calloc(1, sizeof *s);
    comprueba(&g, s != NULL, "forms_300: calloc");
    if (!s) return;
    const int n_forms = 300;
    size_t off[306];
    memset(off, 0, sizeof off);
    salida_texto(s, "%%PDF-1.7\n");
    off[1] = s->n;
    salida_texto(s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s->n;
    salida_texto(s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s->n;
    salida_texto(s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                 "/Resources << /XObject << /F 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
    static const char cont[] = "/F Do";
    off[4] = s->n;
    salida_texto(s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    for (int i = 0; i < n_forms - 1; i++) {
        int id = 5 + i;
        off[id] = s->n;
        salida_texto(s,
                     "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                     "/Resources << /XObject << /F %d 0 R >> >> /Length 5 >>\n"
                     "stream\n/F Do\nendstream\nendobj\n",
                     id, id + 1);
    }
    int leaf = 5 + n_forms - 1;
    off[leaf] = s->n;
    static const char hoja[] = "1 0 0 rg 0 0 10 10 re f";
    salida_texto(s,
                 "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                 "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 leaf, sizeof hoja - 1, hoja);
    size_t inicio = s->n;
    salida_texto(s, "xref\n0 %d\n0000000000 65535 f \n", leaf + 1);
    for (int i = 1; i <= leaf; i++) salida_texto(s, "%010zu 00000 n \n", off[i]);
    salida_texto(s, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
                 leaf + 1, inicio);

    char ruta[4096];
    int listo = salida_temporal(s, ruta, sizeof ruta);
    comprueba(&g, listo, "forms_300: pdf temporal");
    if (!listo) {
        free(s);
        return;
    }
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "forms_300: abrir pdf");
    if (doc) {
        PdfPagina *pag = pdf_pagina(doc, 1);
        if (pag) {
            Dispositivo d = dispositivo_grabador();
            e = contenido_ejecutar(doc, pag, &d, &g);
            comprueba(&g, e == A_OK && g.n_rellenar == 1,
                      "forms_300: 300 Forms anidados pintan la hoja");
            pdf_pagina_libre(pag);
        }
        pdf_cerrar(doc);
    }

    // DAG exponencial: 15 niveles × 10 llamadas al siguiente + /Z Do al final.
    memset(&g, 0, sizeof g);
    memset(s, 0, sizeof *s);
    memset(off, 0, sizeof off);
    const int niv = 15;
    salida_texto(s, "%%PDF-1.7\n");
    off[1] = s->n;
    salida_texto(s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s->n;
    salida_texto(s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s->n;
    salida_texto(s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                 "/Resources << /XObject << /F0 5 0 R /Z %d 0 R >> >> /Contents 4 0 R >>\nendobj\n",
                 5 + niv);
    static const char c2[] = "/F0 Do /Z Do";
    off[4] = s->n;
    salida_texto(s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof c2 - 1, c2);
    for (int i = 0; i < niv - 1; i++) {
        int id = 5 + i;
        char dic[256];
        size_t pd = 0;
        for (int j = 0; j < 10; j++)
            pd += (size_t)snprintf(dic + pd, sizeof dic - pd, "/A%d %d 0 R ", j, id + 1);
        static const char body[] =
            "/A0 Do /A1 Do /A2 Do /A3 Do /A4 Do /A5 Do /A6 Do /A7 Do /A8 Do /A9 Do";
        off[id] = s->n;
        salida_texto(s,
                     "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                     "/Resources << /XObject << %s>> >> /Length %zu >>\n"
                     "stream\n%s\nendstream\nendobj\n",
                     id, dic, sizeof body - 1, body);
    }
    int h_id = 5 + niv - 1;
    off[h_id] = s->n;
    salida_texto(s,
                 "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                 "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 h_id, sizeof hoja - 1, hoja);
    int z_id = 5 + niv;
    off[z_id] = s->n;
    static const char hz[] = "0 0 1 rg 50 50 20 20 re f";
    salida_texto(s,
                 "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                 "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 z_id, sizeof hz - 1, hz);
    inicio = s->n;
    salida_texto(s, "xref\n0 %d\n0000000000 65535 f \n", z_id + 1);
    for (int i = 1; i <= z_id; i++) salida_texto(s, "%010zu 00000 n \n", off[i]);
    salida_texto(s, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
                 z_id + 1, inicio);

    listo = salida_temporal(s, ruta, sizeof ruta);
    free(s);
    comprueba(&g, listo, "forms_dag: pdf temporal");
    if (!listo) return;
    doc = NULL;
    e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "forms_dag: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_rellenar >= 2 && fabs(g.ultimo_color.b - 1.0) < 1e-4,
                  "forms_dag: termina y dibuja /Z Do azul");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_letras_avance_cero(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[6];
    memset(off, 0, sizeof off);
    const size_t n_rep = 8192;
    size_t cap = n_rep + 128;
    char *cont = (char *)malloc(cap);
    comprueba(&g, cont != NULL, "letras_cero: malloc");
    if (!cont) return;
    int p = snprintf(cont, cap, "BT /F 50 Tf -30 Tc 100 100 Td (");
    if (p < 0 || (size_t)p >= cap - n_rep) {
        free(cont);
        return;
    }
    memset(cont + p, 'a', n_rep);
    p += (int)n_rep;
    int q = snprintf(cont + p, cap - (size_t)p, ") Tj ET");
    if (q < 0 || (size_t)q >= cap - (size_t)p) {
        free(cont);
        return;
    }
    p += q;
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                 "/Resources << /Font << /F 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %d >>\nstream\n%s\nendstream\nendobj\n", p, cont);
    free(cont);
    off[5] = s.n;
    salida_texto(&s,
                 "5 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>\nendobj\n");
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 6\n0000000000 65535 f \n");
    for (int i = 1; i <= 5; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "letras_cero: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "letras_cero: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_texto == 1 && g.ultimo_texto_n == 1,
                  "letras_cero: colapsa rafaga identica de avance nulo a 1 glifo");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_texto_grosor_ctm(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    // CTM = 0.05, w = 2, Tm = 20: grosor_trazo se escala solo por CTM (2 * 0.05 = 0.1), nunca por Tm.
    int r = ejecuta(&g, "0.05 0 0 0.05 0 0 cm 2 w BT /F1 1 Tf 20 0 0 20 0 0 Tm 2 Tr (A) Tj ET", NULL);
    comprueba(&g, r == A_OK && g.n_texto == 1, "texto grosor ctm: ejecuta");
    comprueba(&g, cerca(g.ultimo_grosor_trazo, 0.1),
              "texto grosor ctm: escala por CTM sin Tm (0.1)");

    // 0 w debe pasar -1.0 como centinela explícito de línea capilar.
    memset(&g, 0, sizeof g);
    r = ejecuta(&g, "0 w BT /F1 10 Tf 2 Tr (A) Tj ET", NULL);
    comprueba(&g, r == A_OK && g.n_texto == 1, "texto grosor 0: ejecuta");
    comprueba(&g, g.ultimo_grosor_trazo == -1.0,
              "texto grosor 0: centinela -1.0");

    // Guiones y fase escalados por CTM (0.5).
    memset(&g, 0, sizeof g);
    r = ejecuta(&g, "0.5 0 0 0.5 0 0 cm [10 5] 2 d 4 w BT /F1 10 Tf 2 Tr (A) Tj ET", NULL);
    comprueba(&g, r == A_OK && g.n_texto == 1, "texto guion ctm: ejecuta");
    comprueba(&g, cerca(g.ultimo_grosor_trazo, 2.0), "texto guion ctm: grosor 2.0");
    comprueba(&g, g.ultimo_n_guion_trazo == 2 &&
                      cerca(g.ultimo_guion_trazo[0], 5.0) &&
                      cerca(g.ultimo_guion_trazo[1], 2.5) &&
                      cerca(g.ultima_fase_trazo, 1.0),
              "texto guion ctm: guiones [5 2.5] fase 1.0");
}

static void prueba_guion_mil(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    salida_texto(&s, "q [");
    for (int i = 0; i < 1202; i++) salida_texto(&s, "%d ", (i & 1) ? 2 : 3);
    salida_texto(&s, "] 1 d q [5 5] 0 d 0 0 m 100 0 l S Q 0 0 m 100 0 l S Q");
    Dispositivo d = dispositivo_grabador();
    AEstado e = contenido_ejecutar_bytes(NULL, (const uint8_t *)s.datos, s.n, NULL, &d, &g, NULL);
    comprueba(&g, e == A_OK && g.n_trazar == 2, "guion_mil: ejecuta 2 trazos");
    comprueba(&g, g.ultimo_n_guion == 1202 && cerca(g.ultima_fase, 1.0),
              "guion_mil: conserva 1202 guiones tras q/Q");
}

static void prueba_mosaico_anclado(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[8] = {0};
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                 "/Resources << /Pattern << /P1 5 0 R >> /XObject << /F1 6 0 R >> >> "
                 "/Contents 4 0 R >>\nendobj\n");
    static const char cont[] = "/Pattern cs /P1 scn 1 0 0 1 50 0 cm /F1 Do";
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    static const char pat[] = "0 0 10 10 re f";
    off[5] = s.n;
    salida_texto(&s,
                 "5 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
                 "/BBox [0 0 10 10] /XStep 10 /YStep 10 /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof pat - 1, pat);
    static const char frm[] = "0 0 20 20 re f";
    off[6] = s.n;
    salida_texto(&s,
                 "6 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 20 20] "
                 "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof frm - 1, frm);
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 7\n0000000000 65535 f \n");
    for (int i = 1; i <= 6; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "mosaico_anclado: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "mosaico_anclado: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_patron == 1 && cerca(g.ultima_matriz_patron.e, 0.0),
                  "mosaico_anclado: patron queda anclado en ctm de scn");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_texto_se_tapa(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[7] = {0};
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                 "/Resources << /ExtGState << /GS1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
    static const char cont[] = "BT /F1 12 Tf (A) Tj /GS1 gs (B) Tj ET";
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    off[5] = s.n;
    salida_texto(&s, "5 0 obj\n<< /Type /ExtGState /ca 0.5 >>\nendobj\n");
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 6\n0000000000 65535 f \n");
    for (int i = 1; i <= 5; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "texto_se_tapa: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "texto_se_tapa: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_grupos >= 1 && g.knockouts[0] == 1,
                  "texto_se_tapa: abre grupo knockout desde primer glifo si hay gs en BT");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_mascara_de_imagen_manda(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[9] = {0};
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                 "/Resources << /ExtGState << /GS1 5 0 R >> /XObject << /Im1 6 0 R >> >> "
                 "/Contents 4 0 R >>\nendobj\n");
    static const char cont[] = "/GS1 gs /Im1 Do";
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    off[5] = s.n;
    salida_texto(&s, "5 0 obj\n<< /Type /ExtGState /SMask << /S /Alpha /G 7 0 R >> >>\nendobj\n");
    static const char px[] = "\xff";
    off[6] = s.n;
    salida_texto(&s,
                 "6 0 obj\n<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
                 "/ColorSpace /DeviceGray /BitsPerComponent 8 /SMask 8 0 R /Length 1 >>\nstream\n%s\nendstream\nendobj\n",
                 px);
    static const char fg[] = "0 0 10 10 re f";
    off[7] = s.n;
    salida_texto(&s,
                 "7 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 10 10] "
                 "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof fg - 1, fg);
    off[8] = s.n;
    salida_texto(&s,
                 "8 0 obj\n<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
                 "/ColorSpace /DeviceGray /BitsPerComponent 8 /Length 1 >>\nstream\n%s\nendstream\nendobj\n",
                 px);
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 9\n0000000000 65535 f \n");
    for (int i = 1; i <= 8; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 9 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "mascara_imagen_manda: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "mascara_imagen_manda: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_imagen == 1 && (g.n_grupos == 0 || g.con_mascara[0] == 0),
                  "mascara_imagen_manda: SMask de imagen suprime SMask de ExtGState");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_contorno_con_mosaico(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[7] = {0};
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                 "/Resources << /Pattern << /P1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
    static const char cont[] = "/Pattern CS /P1 SCN BT /F1 20 Tf 2 Tr (A) Tj ET";
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    static const char pat[] = "0 0 10 10 re f";
    off[5] = s.n;
    salida_texto(&s,
                 "5 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
                 "/BBox [0 0 10 10] /XStep 10 /YStep 10 /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof pat - 1, pat);
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 6\n0000000000 65535 f \n");
    for (int i = 1; i <= 5; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "contorno_mosaico: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "contorno_mosaico: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_trazar_patron == 1 && g.n_texto == 1 &&
                          g.ultimo_modo_render == 0,
                  "contorno_mosaico: traza contorno con patron y rellena con texto mr=0");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_v090_opacidad_imagen(void) {
    Grabador g;
    memset(&g, 0, sizeof g);
    Salida s;
    memset(&s, 0, sizeof s);
    size_t off[6] = {0};
    salida_texto(&s, "%%PDF-1.7\n");
    off[1] = s.n;
    salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = s.n;
    salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = s.n;
    salida_texto(&s,
                 "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                 "/Resources << /ExtGState << /GS1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
    static const char cont[] = "/GS1 gs BI /W 1 /H 1 /CS /G /BPC 8 ID A EI";
    off[4] = s.n;
    salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof cont - 1, cont);
    off[5] = s.n;
    salida_texto(&s, "5 0 obj\n<< /Type /ExtGState /ca 0.5 >>\nendobj\n");
    size_t inicio = s.n;
    salida_texto(&s, "xref\n0 6\n0000000000 65535 f \n");
    for (int i = 1; i <= 5; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
    salida_texto(&s, "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = salida_temporal(&s, ruta, sizeof ruta);
    comprueba(&g, listo, "v090_opacidad_imagen: pdf temporal");
    if (!listo) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    comprueba(&g, e == A_OK && doc != NULL, "v090_opacidad_imagen: abrir pdf");
    if (!doc) return;
    PdfPagina *pag = pdf_pagina(doc, 1);
    if (pag) {
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pag, &d, &g);
        comprueba(&g, e == A_OK && g.n_imagen == 1 && g.n_grupos == 1 &&
                          fabs(g.alfas[0] - 0.5) < 1e-6 &&
                          fabs(g.ultima_opacidad - 1.0) < 1e-6,
                  "v090_opacidad_imagen: grupo aplica ca=0.5 e imagen recibe 1.0");
        pdf_pagina_libre(pag);
    }
    pdf_cerrar(doc);
}

static void prueba_wave2_wt3(void) {
    // 1. forms_aba / forms_ca_dentro: el memo no omite Form intercalado ni Form con /gs.
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        Salida s;
        memset(&s, 0, sizeof s);
        size_t off[9] = {0};
        salida_texto(&s, "%%PDF-1.7\n");
        off[1] = s.n;
        salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = s.n;
        salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = s.n;
        salida_texto(&s,
                     "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                     "/Resources << /XObject << /A 5 0 R /B 6 0 R /C 7 0 R >> >> "
                     "/Contents 4 0 R >>\nendobj\n");
        static const char cont[] = "/A Do /B Do /A Do /C Do /C Do";
        off[4] = s.n;
        salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cont - 1, cont);
        static const char fa[] = "1 0 0 rg 0 0 10 10 re f";
        off[5] = s.n;
        salida_texto(&s,
                     "5 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                     "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof fa - 1, fa);
        static const char fb[] = "0 1 0 rg 0 0 10 10 re f";
        off[6] = s.n;
        salida_texto(&s,
                     "6 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                     "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof fb - 1, fb);
        static const char fc[] = "/G gs 0 0 1 rg 0 0 10 10 re f";
        off[7] = s.n;
        salida_texto(&s,
                     "7 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                     "/Resources << /ExtGState << /G 8 0 R >> >> /Length %zu >>\n"
                     "stream\n%s\nendstream\nendobj\n",
                     sizeof fc - 1, fc);
        off[8] = s.n;
        salida_texto(&s, "8 0 obj\n<< /Type /ExtGState /ca 0.5 >>\nendobj\n");
        size_t inicio = s.n;
        salida_texto(&s, "xref\n0 9\n0000000000 65535 f \n");
        for (int i = 1; i <= 8; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
        salida_texto(&s, "trailer\n<< /Size 9 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

        char ruta[4096];
        int listo = salida_temporal(&s, ruta, sizeof ruta);
        if (listo) {
            PdfDoc *doc = NULL;
            AEstado e = pdf_abrir(ruta, &doc);
            unlink(ruta);
            if (e == A_OK && doc) {
                PdfPagina *pag = pdf_pagina(doc, 1);
                if (pag) {
                    Dispositivo d = dispositivo_grabador();
                    e = contenido_ejecutar(doc, pag, &d, &g);
                    comprueba(&g, e == A_OK && g.n_rellenar == 5,
                              "wave2_wt3: forms_aba + forms_ca_dentro dibujan las 5 llamadas");
                    pdf_pagina_libre(pag);
                }
                pdf_cerrar(doc);
            }
        }
    }

    // 2. ocmd_not_65 y ocmd_not_66: /VE con 65 y 66 niveles de /Not.
    for (int prof = 65; prof <= 66; prof++) {
        Grabador g;
        memset(&g, 0, sizeof g);
        Salida s;
        memset(&s, 0, sizeof s);
        size_t off[7] = {0};
        salida_texto(&s, "%%PDF-1.7\n");
        off[1] = s.n;
        salida_texto(&s,
                     "1 0 obj\n<< /Type /Catalog /Pages 2 0 R "
                     "/OCProperties << /OCGs [5 0 R] /D << /ON [5 0 R] >> >> >>\nendobj\n");
        off[2] = s.n;
        salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = s.n;
        salida_texto(&s,
                     "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                     "/Resources << /Properties << /M 6 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        static const char cont[] = "/OC /M BDC 0 0 10 10 re f EMC";
        off[4] = s.n;
        salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cont - 1, cont);
        off[5] = s.n;
        salida_texto(&s, "5 0 obj\n<< /Type /OCG /Name (L) >>\nendobj\n");
        off[6] = s.n;
        salida_texto(&s, "6 0 obj\n<< /Type /OCMD /VE ");
        for (int i = 0; i < prof; i++) salida_texto(&s, "[/Not ");
        salida_texto(&s, "5 0 R");
        for (int i = 0; i < prof; i++) salida_texto(&s, "]");
        salida_texto(&s, " >>\nendobj\n");
        size_t inicio = s.n;
        salida_texto(&s, "xref\n0 7\n0000000000 65535 f \n");
        for (int i = 1; i <= 6; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
        salida_texto(&s, "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

        char ruta[4096];
        int listo = salida_temporal(&s, ruta, sizeof ruta);
        if (listo) {
            PdfDoc *doc = NULL;
            AEstado e = pdf_abrir(ruta, &doc);
            unlink(ruta);
            if (e == A_OK && doc) {
                PdfPagina *pag = pdf_pagina(doc, 1);
                if (pag) {
                    Dispositivo d = dispositivo_grabador();
                    e = contenido_ejecutar(doc, pag, &d, &g);
                    int espera = (prof % 2 == 0) ? 1 : 0;
                    comprueba(&g, e == A_OK && g.n_rellenar == espera,
                              prof == 65 ? "wave2_wt3: ocmd_not_65 oculta"
                                         : "wave2_wt3: ocmd_not_66 muestra");
                    pdf_pagina_libre(pag);
                }
                pdf_cerrar(doc);
            }
        }
    }

    // 3. icc_cuatro_inicial: ICCBased /N 4 arranca en [0,0,0,0] (blanco).
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        Salida s;
        memset(&s, 0, sizeof s);
        size_t off[6] = {0};
        salida_texto(&s, "%%PDF-1.7\n");
        off[1] = s.n;
        salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = s.n;
        salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = s.n;
        salida_texto(&s,
                     "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                     "/Resources << /ColorSpace << /I4 [/ICCBased 5 0 R] >> >> "
                     "/Contents 4 0 R >>\nendobj\n");
        static const char cont[] = "/I4 cs 0 0 10 10 re f";
        off[4] = s.n;
        salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cont - 1, cont);
        off[5] = s.n;
        salida_texto(&s,
                     "5 0 obj\n<< /N 4 /Alternate /DeviceCMYK /Length 0 >>\n"
                     "stream\n\nendstream\nendobj\n");
        size_t inicio = s.n;
        salida_texto(&s, "xref\n0 6\n0000000000 65535 f \n");
        for (int i = 1; i <= 5; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
        salida_texto(&s, "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

        char ruta[4096];
        int listo = salida_temporal(&s, ruta, sizeof ruta);
        if (listo) {
            PdfDoc *doc = NULL;
            AEstado e = pdf_abrir(ruta, &doc);
            unlink(ruta);
            if (e == A_OK && doc) {
                PdfPagina *pag = pdf_pagina(doc, 1);
                if (pag) {
                    Dispositivo d = dispositivo_grabador();
                    e = contenido_ejecutar(doc, pag, &d, &g);
                    comprueba(&g, e == A_OK && g.n_rellenar == 1 &&
                                      g.ultimo_color.r > 0.9f && g.ultimo_color.g > 0.9f &&
                                      g.ultimo_color.b > 0.9f,
                              "wave2_wt3: icc_cuatro_inicial inicia en 0,0,0,0 (blanco)");
                    pdf_pagina_libre(pag);
                }
                pdf_cerrar(doc);
            }
        }
    }

    // 4. recorte_de_espacios: 7 Tr (  ) Tj con fuente fallback no recorta.
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        const char *flujo = "BT /F1 12 Tf 7 Tr (  ) Tj ET";
        Dispositivo d = dispositivo_grabador();
        AEstado e = contenido_ejecutar_bytes(NULL, (const uint8_t *)flujo, strlen(flujo),
                                             NULL, &d, &g, NULL);
        comprueba(&g, e == A_OK && g.n_recortar == 0,
                  "wave2_wt3: recorte_de_espacios no añade contorno de recorte");
    }

    // 5. textos_sin_cerrar: secuencia de BT sin ET no cuelga ni falla.
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        char flujo[2048];
        size_t pos = 0;
        for (int i = 0; i < 600 && pos + 3 < sizeof flujo; i++) {
            memcpy(flujo + pos, "BT ", 3);
            pos += 3;
        }
        Dispositivo d = dispositivo_grabador();
        AEstado e = contenido_ejecutar_bytes(NULL, (const uint8_t *)flujo, pos,
                                             NULL, &d, &g, NULL);
        comprueba(&g, e == A_OK, "wave2_wt3: textos_sin_cerrar termina OK");
    }

    // 6. gs_un_millon: /GS1 gs repetido reutiliza el último ExtGState.
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        Salida s;
        memset(&s, 0, sizeof s);
        size_t off[6] = {0};
        salida_texto(&s, "%%PDF-1.7\n");
        off[1] = s.n;
        salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = s.n;
        salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = s.n;
        salida_texto(&s,
                     "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                     "/Resources << /ExtGState << /GS1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        static const char cont[] = "/GS1 gs /GS1 gs 2 w /GS1 gs 0 0 10 10 re S";
        off[4] = s.n;
        salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cont - 1, cont);
        off[5] = s.n;
        salida_texto(&s, "5 0 obj\n<< /Type /ExtGState /LW 5 /D [[3 2] 1] >>\nendobj\n");
        size_t inicio = s.n;
        salida_texto(&s, "xref\n0 6\n0000000000 65535 f \n");
        for (int i = 1; i <= 5; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
        salida_texto(&s, "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

        char ruta[4096];
        int listo = salida_temporal(&s, ruta, sizeof ruta);
        if (listo) {
            PdfDoc *doc = NULL;
            AEstado e = pdf_abrir(ruta, &doc);
            unlink(ruta);
            if (e == A_OK && doc) {
                PdfPagina *pag = pdf_pagina(doc, 1);
                if (pag) {
                    Dispositivo d = dispositivo_grabador();
                    e = contenido_ejecutar(doc, pag, &d, &g);
                    comprueba(&g, e == A_OK && g.n_trazar == 1 &&
                                      fabs(g.ultimo_grosor - 5.0) < 1e-6 &&
                                      g.ultimo_n_guion == 2,
                              "wave2_wt3: gs_un_millon invalida caché tras 2 w y reaplica /GS1");
                    pdf_pagina_libre(pag);
                }
                pdf_cerrar(doc);
            }
        }
    }
}

static void prueba_wave3_wt2(void) {
    // 1. type3_se_tapa: el grupo knockout de BT no se cierra al salir de un CharProc Type 3.
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        Salida s;
        memset(&s, 0, sizeof s);
        size_t off[8] = {0};
        salida_texto(&s, "%%PDF-1.7\n");
        off[1] = s.n;
        salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = s.n;
        salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = s.n;
        salida_texto(&s,
                     "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                     "/Resources << /Font << /T 5 0 R >> /ExtGState << /A 7 0 R >> >> "
                     "/Contents 4 0 R >>\nendobj\n");
        static const char cont[] = "BT /T 200 Tf 1 0 0 rg (A) Tj /A gs (A) Tj ET";
        off[4] = s.n;
        salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cont - 1, cont);
        off[5] = s.n;
        salida_texto(&s,
                     "5 0 obj\n<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] "
                     "/FontMatrix [0.001 0 0 0.001 0 0] "
                     "/CharProcs << /a 6 0 R >> "
                     "/Encoding << /Type /Encoding /Differences [65 /a] >> "
                     "/FirstChar 65 /LastChar 65 /Widths [500] >>\nendobj\n");
        static const char cp[] = "500 0 d0 0 0 400 400 re f";
        off[6] = s.n;
        salida_texto(&s, "6 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cp - 1, cp);
        off[7] = s.n;
        salida_texto(&s, "7 0 obj\n<< /Type /ExtGState /ca 0.5 >>\nendobj\n");
        size_t inicio = s.n;
        salida_texto(&s, "xref\n0 8\n0000000000 65535 f \n");
        for (int i = 1; i <= 7; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
        salida_texto(&s, "trailer\n<< /Size 8 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

        char ruta[4096];
        int listo = salida_temporal(&s, ruta, sizeof ruta);
        comprueba(&g, listo, "type3_se_tapa: pdf temporal");
        if (listo) {
            PdfDoc *doc = NULL;
            AEstado e = pdf_abrir(ruta, &doc);
            unlink(ruta);
            comprueba(&g, e == A_OK && doc != NULL, "type3_se_tapa: abrir pdf");
            if (doc) {
                PdfPagina *pag = pdf_pagina(doc, 1);
                if (pag) {
                    Dispositivo d = dispositivo_grabador();
                    e = contenido_ejecutar(doc, pag, &d, &g);
                    comprueba(&g,
                              e == A_OK && g.n_grupos == 1 && g.knockouts[0] == 1 &&
                                  g.grupos_abiertos == 0 && g.n_rellenar == 2,
                              "type3_se_tapa: un solo grupo knockout en todo el BT");
                    pdf_pagina_libre(pag);
                }
                pdf_cerrar(doc);
            }
        }
    }

    // 2. form_default_tercera: /DefaultRGB DeviceN no se sustituye dos veces dentro de un Form.
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        Salida s;
        memset(&s, 0, sizeof s);
        size_t off[8] = {0};
        salida_texto(&s, "%%PDF-1.7\n");
        off[1] = s.n;
        salida_texto(&s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = s.n;
        salida_texto(&s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = s.n;
        salida_texto(&s,
                     "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                     "/Resources << /ColorSpace << /DefaultRGB 6 0 R >> "
                     "/XObject << /F 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        static const char cont[] = "/F Do";
        off[4] = s.n;
        salida_texto(&s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof cont - 1, cont);
        static const char fbody[] = "1 0 0 rg 0 0 10 10 re f";
        off[5] = s.n;
        salida_texto(&s,
                     "5 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                     "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof fbody - 1, fbody);
        off[6] = s.n;
        salida_texto(&s, "6 0 obj\n[/DeviceN [/R /G /B] /DeviceRGB 7 0 R]\nendobj\n");
        static const char fn[] = "{ 3 1 roll }";
        off[7] = s.n;
        salida_texto(&s,
                     "7 0 obj\n<< /FunctionType 4 /Domain [0 1 0 1 0 1] "
                     "/Range [0 1 0 1 0 1] /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof fn - 1, fn);
        size_t inicio = s.n;
        salida_texto(&s, "xref\n0 8\n0000000000 65535 f \n");
        for (int i = 1; i <= 7; i++) salida_texto(&s, "%010zu 00000 n \n", off[i]);
        salida_texto(&s, "trailer\n<< /Size 8 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

        char ruta[4096];
        int listo = salida_temporal(&s, ruta, sizeof ruta);
        comprueba(&g, listo, "form_default_tercera: pdf temporal");
        if (listo) {
            PdfDoc *doc = NULL;
            AEstado e = pdf_abrir(ruta, &doc);
            unlink(ruta);
            comprueba(&g, e == A_OK && doc != NULL, "form_default_tercera: abrir pdf");
            if (doc) {
                PdfPagina *pag = pdf_pagina(doc, 1);
                if (pag) {
                    Dispositivo d = dispositivo_grabador();
                    e = contenido_ejecutar(doc, pag, &d, &g);
                    // (1,0,0) con { 3 1 roll } una sola vez -> (0,1,0) verde.
                    // Dos veces daría (0,0,1) azul.
                    comprueba(&g,
                              e == A_OK && g.n_rellenar == 1 &&
                                  fabs(g.ultimo_color.r) < 1e-4 &&
                                  fabs(g.ultimo_color.g - 1.0) < 1e-4 &&
                                  fabs(g.ultimo_color.b) < 1e-4,
                              "form_default_tercera: aplica DefaultRGB una sola vez");
                    pdf_pagina_libre(pag);
                }
                pdf_cerrar(doc);
            }
        }
    }

    // 3. forms_fusion: DAG 15 niveles x 10 llamadas con /Group Transparency y hoja /BM /Multiply.
    {
        Grabador g;
        memset(&g, 0, sizeof g);
        Salida *s = (Salida *)calloc(1, sizeof *s);
        comprueba(&g, s != NULL, "forms_fusion: calloc");
        if (!s) return;
        const int niv = 15;
        size_t off[32];
        memset(off, 0, sizeof off);
        int gs_id = 5 + niv + 1;
        int z_id = 5 + niv;
        salida_texto(s, "%%PDF-1.7\n");
        off[1] = s->n;
        salida_texto(s, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = s->n;
        salida_texto(s, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = s->n;
        salida_texto(s,
                     "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                     "/Resources << /XObject << /F0 5 0 R /Z %d 0 R >> >> /Contents 4 0 R >>\nendobj\n",
                     z_id);
        static const char c2[] = "/F0 Do /Z Do";
        off[4] = s->n;
        salida_texto(s, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof c2 - 1, c2);
        for (int i = 0; i < niv - 1; i++) {
            int id = 5 + i;
            char dic[256];
            size_t pd = 0;
            for (int j = 0; j < 10; j++)
                pd += (size_t)snprintf(dic + pd, sizeof dic - pd, "/A%d %d 0 R ", j, id + 1);
            static const char body[] =
                "/A0 Do /A1 Do /A2 Do /A3 Do /A4 Do /A5 Do /A6 Do /A7 Do /A8 Do /A9 Do";
            off[id] = s->n;
            salida_texto(s,
                         "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                         "/Group << /S /Transparency >> "
                         "/Resources << /XObject << %s>> >> /Length %zu >>\n"
                         "stream\n%s\nendstream\nendobj\n",
                         id, dic, sizeof body - 1, body);
        }
        int h_id = 5 + niv - 1;
        static const char hoja[] = "/M gs 1 0 0 rg 0 0 10 10 re f";
        off[h_id] = s->n;
        salida_texto(s,
                     "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                     "/Group << /S /Transparency >> "
                     "/Resources << /ExtGState << /M %d 0 R >> >> /Length %zu >>\n"
                     "stream\n%s\nendstream\nendobj\n",
                     h_id, gs_id, sizeof hoja - 1, hoja);
        static const char hz[] = "0 0 1 rg 50 50 20 20 re f";
        off[z_id] = s->n;
        salida_texto(s,
                     "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                     "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     z_id, sizeof hz - 1, hz);
        off[gs_id] = s->n;
        salida_texto(s, "%d 0 obj\n<< /Type /ExtGState /BM /Multiply >>\nendobj\n", gs_id);
        size_t inicio = s->n;
        salida_texto(s, "xref\n0 %d\n0000000000 65535 f \n", gs_id + 1);
        for (int i = 1; i <= gs_id; i++) salida_texto(s, "%010zu 00000 n \n", off[i]);
        salida_texto(s, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
                     gs_id + 1, inicio);

        char ruta[4096];
        int listo = salida_temporal(s, ruta, sizeof ruta);
        free(s);
        comprueba(&g, listo, "forms_fusion: pdf temporal");
        if (listo) {
            PdfDoc *doc = NULL;
            AEstado e = pdf_abrir(ruta, &doc);
            unlink(ruta);
            comprueba(&g, e == A_OK && doc != NULL, "forms_fusion: abrir pdf");
            if (doc) {
                PdfPagina *pag = pdf_pagina(doc, 1);
                if (pag) {
                    Dispositivo d = dispositivo_grabador();
                    e = contenido_ejecutar(doc, pag, &d, &g);
                    comprueba(&g,
                              e == A_OK && g.n_rellenar >= 2 &&
                                  fabs(g.ultimo_color.b - 1.0) < 1e-4,
                              "forms_fusion: termina y dibuja /Z Do azul");
                    pdf_pagina_libre(pag);
                }
                pdf_cerrar(doc);
            }
        }
    }
}

int main(void) {
    prueba_camino();
    prueba_ctm();
    prueba_colores();
    prueba_texto();
    prueba_tj();
    prueba_cadenas();
    prueba_imagen_inline();
    prueba_inline_ei_v070();
    prueba_std14_tj_v070();
    prueba_recortes_duplicados_v070();
    prueba_q_setenta_mil();
    prueba_type3_modo_3();
    prueba_inline_con_nombre();
    prueba_devicen_cuarenta();
    prueba_forms_trescientos_y_dag();
    prueba_letras_avance_cero();
    prueba_recorte();
    prueba_recorte_q();
    prueba_recorte_anidado();
    prueba_texto_recorte();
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
    prueba_extgstate_grupo();
    prueba_patron();
    prueba_curva_recta_y_guion();
    prueba_color_inicial_y_patron_cs();
    prueba_recorte_solapado_y_patron_texto();
    prueba_pdf_iso_wave1c();
    prueba_form_cache_pureza();
    prueba_wt25b();
    prueba_v060_contenido();
    prueba_texto_grosor_ctm();
    prueba_guion_mil();
    prueba_mosaico_anclado();
    prueba_texto_se_tapa();
    prueba_mascara_de_imagen_manda();
    prueba_contorno_con_mosaico();
    prueba_v090_opacidad_imagen();
    prueba_wave2_wt3();
    prueba_wave3_wt2();
    printf("pruebas de contenido: %d fallos\n", fallos_totales);
    return fallos_totales ? 1 : 0;
}
