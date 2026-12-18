// Adaptador de Anacleto para la arena. Protocolo: ver ../comun.h.
//
//   anacleto FICHERO.pdf LADO_PX PREFIJO PAGINA [PAGINA...]
//
// Abre el documento una vez, informa del tiempo de apertura y del número de
// páginas, y por cada página pedida mide el tiempo de abrirla y calcular su
// tamaño, informa en puntos y en píxeles (con el lado mayor a LADO_PX) y guarda
// PREFIJO_pN.ppm. Todavía no hay dispositivo de dibujo: el PPM sale blanco.
//
// Respeta SIGTERM (y SIGINT): sale con 128+señal (143 con SIGTERM) sin dejar
// ficheros temporales a medias.

#include <signal.h>

// comun.h y anacleto.h definen cada uno un ahora(). Se incluye primero comun.h
// y se renombra el de anacleto.h para que no choquen; el que usa el adaptador es
// el del protocolo.
#include "comun.h"
#define ahora ahora_anacleto
#include "anacleto.h"
#undef ahora

#include "pdf.h"

static volatile sig_atomic_t senal_recibida = 0;

static void al_recibir_senal(int s) { senal_recibida = s; }

static int instalar_senales(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = al_recibir_senal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // sin SA_RESTART: que las esperas largas se enteren
    if (sigaction(SIGTERM, &sa, NULL) != 0) return -1;
    if (sigaction(SIGINT, &sa, NULL) != 0) return -1;
    return 0;
}

// Código de salida pedido: 143 con SIGTERM (128 + 15).
static int codigo_senal(void) {
    return 128 + (senal_recibida ? (int)senal_recibida : SIGTERM);
}

static const char *mensaje_estado(AEstado e) {
    switch (e) {
        case A_OK: return "sin error";
        case A_ERR_FORMATO: return "el PDF no sigue la especificación";
        case A_ERR_MEMORIA: return "sin memoria";
        case A_ERR_IO: return "no se pudo leer el fichero";
        case A_ERR_LIMITE: return "el documento pide más de lo que se puede dar";
        case A_ERR_PAGINA: return "la página no se pudo abrir";
    }
    return "error desconocido";
}

// Escribe un PPM P6 blanco de w×h. Escribe en un temporal y renombra al final:
// si llega SIGTERM a mitad, no queda un PPM a medias. Devuelve 0 si fue bien.
static int guardar_blanco(const char *ruta, int w, int h) {
    char temporal[4200];
    int largo = snprintf(temporal, sizeof temporal, "%s.tmp", ruta);
    if (largo < 0 || (size_t)largo >= sizeof temporal) return 1;
    FILE *f = fopen(temporal, "wb");
    if (!f) return 1;
    int mal = 0;
    if (fprintf(f, "P6\n# TODO: conectar el dispositivo\n%d %d\n255\n", w, h) < 0) mal = 1;
    unsigned char *fila = mal ? NULL : a_malloc((size_t)w * 3);
    if (!mal && !fila) mal = 1;
    if (fila) memset(fila, 0xff, (size_t)w * 3);  // blanco
    for (int y = 0; !mal && y < h; y++) {
        if (senal_recibida) { mal = 1; break; }
        if (fwrite(fila, 1, (size_t)w * 3, f) != (size_t)w * 3) mal = 1;
    }
    free(fila);
    if (fclose(f) != 0) mal = 1;
    if (mal) {
        remove(temporal);
        return 1;
    }
    if (rename(temporal, ruta) != 0) {
        remove(temporal);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "uso: %s FICHERO.pdf LADO_PX PREFIJO PAGINA [PAGINA...]\n", argv[0]);
        return 2;
    }
    instalar_senales();
    evento_motor("Anacleto", ANACLETO_VERSION);

    const char *fichero = argv[1];
    const char *prefijo = argv[3];
    int lado = atoi(argv[2]);
    if (lado < 1) lado = 1000;
    if (lado > 100000) lado = 100000;  // que un lado absurdo no desborde int

    double t = ahora();
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(fichero, &doc);
    if (e != A_OK || !doc) {
        evento_error("abrir", 0, e != A_OK ? mensaje_estado(e) : "pdf_abrir no devolvió documento");
        return 1;
    }
    int n = pdf_paginas(doc);
    if (n < 0) n = 0;
    evento_abrir(ahora() - t, n);
    if (senal_recibida) {
        pdf_cerrar(doc);
        return codigo_senal();
    }

    int fallos = 0;
    for (int i = 4; i < argc; i++) {
        if (senal_recibida) break;
        int p = atoi(argv[i]);
        if (p < 1 || (n > 0 && p > n)) {
            evento_error("pagina", p, "la página no existe");
            fallos++;
            continue;
        }
        t = ahora();
        // pdf.h numera las páginas desde 0; la arena, desde 1.
        PdfPagina *pag = pdf_pagina(doc, p - 1);
        if (!pag) {
            evento_error("pagina", p, "no se pudo abrir la página");
            fallos++;
            continue;
        }
        Rect caja = pdf_pagina_caja(pag);
        int rotacion = pdf_pagina_rotacion(pag);
        double userunit = pdf_pagina_userunit(pag);
        double w = caja.x1 - caja.x0, h = caja.y1 - caja.y0;
        if (!isfinite(w) || !isfinite(h) || w <= 0 || h <= 0) { w = 612; h = 792; }
        if (!isfinite(userunit) || userunit <= 0) userunit = 1;
        w *= userunit;  // de unidades de usuario a puntos
        h *= userunit;
        rotacion = ((rotacion % 360) + 360) % 360;
        if (rotacion == 90 || rotacion == 270) {
            double aux = w;
            w = h;
            h = aux;
        }
        int wpx, hpx;
        encajar(w, h, lado, &wpx, &hpx);
        if ((long long)wpx * hpx > 268435456) {  // 256 Mpx: con más no hay dibujo digno
            evento_error("pagina", p, "la página pide demasiados píxeles para este lado");
            pdf_pagina_libre(pag);
            fallos++;
            continue;
        }
        evento_pagina(p, ahora() - t, w, h, wpx, hpx);

        // TODO: conectar el dispositivo; por ahora solo se escribe el fondo blanco.
        char ruta[4096];
        ruta_ppm(ruta, sizeof ruta, prefijo, p);
        int r = guardar_blanco(ruta, wpx, hpx);
        pdf_pagina_libre(pag);
        if (senal_recibida) {
            pdf_cerrar(doc);
            return codigo_senal();
        }
        if (r != 0) {
            evento_error("pagina", p, "no se pudo escribir el PPM");
            fallos++;
        }
    }
    pdf_cerrar(doc);
    if (senal_recibida) return codigo_senal();
    return fallos ? 1 : 0;
}
