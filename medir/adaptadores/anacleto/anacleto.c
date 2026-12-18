// Adaptador de Anacleto para la arena. Protocolo: ver ../comun.h.
//
//   anacleto FICHERO.pdf LADO_PX PREFIJO PAGINA [PAGINA...]
//
// Abre el documento una vez, construye el índice del árbol de páginas y, por
// cada página pedida, mide el tiempo de localizarla y calcular su tamaño,
// informa en puntos y en píxeles (con el lado mayor a LADO_PX) y guarda
// PREFIJO_pN.ppm.
//
// El índice de arbol.h es la vía para documentos con muchísimas páginas: su
// árbol puede ser una cadena degenerada de 1 M de niveles, y tras un único
// recorrido pedir la página n es O(1) (12 bytes por página en el índice). Si el
// índice no se puede construir, se usa pdf_pagina, que recorre el árbol desde
// la raíz en cada petición. En documentos normales el coste es el mismo (un
// recorrido) y en los enormes el índice ahorra uno por página pedida.
//
// Todavía no hay dispositivo de dibujo conectado: el PPM sale con el fondo
// blanco (ver el TODO del bucle de páginas).
//
// Respeta SIGTERM (y SIGINT): sale con 128+señal (143 con SIGTERM, 130 con
// SIGINT) sin dejar ficheros temporales a medias.

#include <signal.h>

// comun.h y anacleto.h definen cada uno un ahora(). Se incluye primero comun.h
// y se renombra el de anacleto.h para que no choquen; el que usa el adaptador es
// el del protocolo. La ruta es relativa al fichero para no depender de que el
// compilador reciba -I medir/adaptadores.
#include "../comun.h"
#define ahora ahora_anacleto
#include "anacleto.h"
#undef ahora

#include "arbol.h"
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

// Código de salida pedido: 128+señal (143 con SIGTERM, 130 con SIGINT).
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
// si llega SIGTERM a mitad, no queda un PPM a medias.
//
// TODO: conectar el dispositivo de dibujo. Cuando esté, esta función recibirá el
// lienzo ya dibujado (raster.h: Lienzo y lienzo_a_rgb) en vez de rellenar de
// blanco. El dibujo irá antes del evento `pagina` (su tiempo se mide) y el
// volcado a PPM después (fuera de la medición), como pide el protocolo.
static int guardar_blanco(const char *ruta, int w, int h) {
    if (senal_recibida) return 1;
    char temporal[4200];
    int largo = snprintf(temporal, sizeof temporal, "%s.tmp", ruta);
    if (largo < 0 || (size_t)largo >= sizeof temporal) return 1;
    FILE *f = fopen(temporal, "wb");
    if (!f) return 1;
    int mal = 0;
    if (fprintf(f, "P6\n%d %d\n255\n", w, h) < 0) mal = 1;
    unsigned char *fila = mal ? NULL : a_malloc((size_t)w * 3);
    if (!mal && !fila) mal = 1;
    if (fila) memset(fila, 0xff, (size_t)w * 3);  // blanco
    for (int y = 0; !mal && y < h; y++) {
        if (senal_recibida) { mal = 1; break; }
        if (fwrite(fila, 1, (size_t)w * 3, f) != (size_t)w * 3) mal = 1;
    }
    free(fila);
    if (!mal && senal_recibida) mal = 1;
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
        if (senal_recibida) return codigo_senal();
        evento_error("abrir", 0, e != A_OK ? mensaje_estado(e) : "pdf_abrir no devolvió documento");
        return 1;
    }

    // Índice del árbol: un recorrido que luego hace O(1) cada página. Si falla
    // (formato raro o sin memoria) el documento sigue siendo válido y se cae a
    // pdf_pagina, que recorre el árbol desde la raíz cada vez. El índice entra
    // en el tiempo de apertura: se paga una sola vez y evita un recorrido por
    // página pedida.
    Arbol *arbol = NULL;
    const PdfObj *raiz = pdf_raiz_paginas(doc);
    if (!raiz) raiz = pdf_catalogo(doc);
    int n = 0;
    if (raiz && arbol_abrir(doc, raiz, &arbol) == A_OK) {
        n = arbol_paginas(arbol);
    } else {
        arbol = NULL;  // arbol_abrir ya lo deja a NULL y libera lo suyo al fallar
        n = pdf_paginas(doc);
    }
    if (n < 0) n = 0;
    evento_abrir(ahora() - t, n);
    if (senal_recibida) {
        arbol_cerrar(arbol);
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
        Rect caja = rect_vacio();
        int rotacion = 0;
        double userunit = 1;
        PdfPagina *pag = NULL;
        if (arbol) {
            // arbol_pagina numera desde 0; la arena, desde 1. La hoja se pone a
            // cero antes por si el compilador no ve que solo se lee si va bien.
            Hoja hoja;
            memset(&hoja, 0, sizeof hoja);
            AEstado pe = arbol_pagina(arbol, p - 1, &hoja);
            if (pe != A_OK) {
                evento_error("pagina", p, mensaje_estado(pe));
                fallos++;
                continue;
            }
            caja = hoja.crop;  // /CropBox ∩ /MediaBox
            if (rect_vacio_p(caja)) caja = hoja.caja;
            rotacion = hoja.rotacion;
            userunit = hoja.userunit;
        } else {
            // pdf.h numera las páginas desde 1, igual que la arena. pdf_pagina_caja
            // ya aplica /UserUnit, así que aquí no se multiplica otra vez.
            pag = pdf_pagina(doc, p);
            if (!pag) {
                evento_error("pagina", p, "no se pudo abrir la página");
                fallos++;
                continue;
            }
            caja = pdf_pagina_caja(pag);
            rotacion = pdf_pagina_rotacion(pag);
        }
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
            if (pag) pdf_pagina_libre(pag);
            fallos++;
            continue;
        }
        // TODO: dibujar la página aquí, antes del evento, para que su tiempo
        // cuente: lienzo_nuevo(wpx, hpx), dispositivo_nuevo(lienzo, pool),
        // contenido_ejecutar(doc, pag, dispositivo, ctx). Con el índice de arbol
        // no hay PdfPagina; pdf.h todavía no da el contenido desde el objeto
        // /Page, así que mientras tanto se abre con pdf_pagina solo para eso.
        evento_pagina(p, ahora() - t, w, h, wpx, hpx);

        char ruta[4096];
        ruta_ppm(ruta, sizeof ruta, prefijo, p);
        int r = guardar_blanco(ruta, wpx, hpx);
        if (pag) pdf_pagina_libre(pag);
        if (senal_recibida) {
            arbol_cerrar(arbol);
            pdf_cerrar(doc);
            return codigo_senal();
        }
        if (r != 0) {
            evento_error("pagina", p, "no se pudo escribir el PPM");
            fallos++;
        }
    }
    arbol_cerrar(arbol);
    pdf_cerrar(doc);
    if (senal_recibida) return codigo_senal();
    return fallos ? 1 : 0;
}
