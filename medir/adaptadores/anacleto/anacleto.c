// Adaptador de Anacleto para la arena. Protocolo: ver ../comun.h.
//
//   anacleto FICHERO.pdf LADO_PX PREFIJO PAGINA [PAGINA...]
//
// Abre el documento una vez, construye el índice del árbol de páginas y, por
// cada página pedida, la localiza, dibuja su contenido en un lienzo del tamaño
// pedido (lado mayor a LADO_PX) y guarda PREFIJO_pN.ppm.
//
// El evento `pagina` lleva el tiempo de localizar y dibujar; el volcado del PPM
// va después y queda fuera de la medición, como en los demás adaptadores.
//
// La matriz inicial del dispositivo lleva el espacio de usuario del PDF al de
// píxeles: recorta la caja visible, aplica /UserUnit una sola vez, gira según
// /Rotate y voltea la y (el PDF crece hacia arriba; el lienzo, hacia abajo).
//
// El índice de arbol.h es la vía para documentos con muchísimas páginas: su
// árbol puede ser una cadena degenerada de 1 M de niveles, y tras un único
// recorrido pedir la página n es O(1) (12 bytes por página en el índice). Si el
// índice no se puede construir, se usa pdf_pagina, que recorre el árbol desde
// la raíz en cada petición. El dibujo necesita un PdfPagina (contenido y
// recursos), que el índice no da, así que con él se abre la página aparte.
//
// Respeta SIGTERM (y SIGINT): sale con 128+señal (143 con SIGTERM, 130 con
// SIGINT) sin dejar ficheros temporales a medias.

// Macros de características antes de cualquier cabecera del sistema: con
// -std=c11 estricto, glibc esconde clock_gettime (comun.h) y sigaction, salvo
// que se pidan; en macOS las expone _DARWIN_C_SOURCE. Se respeta lo que ya
// venga definido, como hace ppm.c.
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <signal.h>

// comun.h y anacleto.h definen cada uno un ahora(). Se incluye primero comun.h
// y se renombra el de anacleto.h para que no choquen; el que usa el adaptador es
// el del protocolo. La ruta es relativa al fichero para no depender de que el
// compilador reciba -I medir/adaptadores.
#include "../comun.h"
#define ahora ahora_anacleto
#include "anacleto.h"
#undef ahora

// contenido.h y raster.h definen cada uno Ruta y ReglaRelleno. Se incluye
// primero contenido.h con los nombres renombrados (lo mismo que hace
// dispositivo.c), después raster.h con los suyos.
#define Ruta RutaContenido
#define ReglaRelleno ReglaRellenoContenido
#include "contenido.h"
#undef ReglaRelleno
#undef Ruta

#include "raster.h"

#include "arbol.h"
#include "hilos.h"
#include "pdf.h"
#include "perfil.h"
#include "ppm.h"

#include "dispositivo.h"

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

// Matriz del espacio de usuario del PDF al de píxeles del lienzo.
//
// `caja` es la caja visible en puntos (ya con /UserUnit), `escala` el factor de
// píxeles por punto del lado mayor y `userunit` el /UserUnit: el contenido viene
// en unidades de usuario, así que se vuelve a meter en la escala. Con la
// rotación de /Rotate (giro horario de la página al mostrarla) la caja se lleva
// a [0, ancho]×[0, alto] del lienzo, con la y volteada.
static Matriz matriz_pagina(Rect caja, int rotacion, double escala, double userunit) {
    double k = escala * userunit;
    switch (rotacion) {
        case 90:
            // La orilla izquierda de la página pasa a ser la de arriba.
            return (Matriz){0, k, k, 0, -caja.y0 * escala, -caja.x0 * escala};
        case 180:
            // Media vuelta: la esquina inferior izquierda acaba arriba a la derecha.
            return (Matriz){-k, 0, 0, k, caja.x1 * escala, -caja.y0 * escala};
        case 270:
            // 270 en horario es 90 en antihorario: la orilla derecha va arriba.
            return (Matriz){0, -k, -k, 0, caja.y1 * escala, caja.x1 * escala};
        default:
            return (Matriz){k, 0, 0, -k, -caja.x0 * escala, caja.y1 * escala};
    }
}

// Tamaño del lienzo: el lado mayor cae exacto en `lado` y el menor se redondea
// hacia arriba. Es lo que hace el lector de referencia del arnés de dibujo
// (MuPDF redondea la caja transformada hacia fuera: suelo del origen y techo del
// extremo): una página A0 (2384×3370 pt) a 300 px tiene el lado menor en
// 212,225…, que MuPDF sube a 213. encajar() de comun.h redondea al más cercano y
// daría 212, y el arnés compara el tamaño exacto y lo marca como distinto.
//
// El lado mayor se fija a `lado` en vez de redondearlo: así un error de coma
// flotante no lo sube a LADO+1. Con el origen de la caja en (0,0) (todas las
// cajas de la arena) el techo del extremo basta; MuPDF incluiría además la parte
// fraccionaria del origen, que aquí no se replica porque la matriz de la página
// ya lleva la caja a (0,0).
static void dimensiones_lienzo(double w, double h, int lado, int *wpx, int *hpx) {
    if (w >= h) {
        *wpx = lado;
        *hpx = (int)ceil(lado * h / w);
    } else {
        *hpx = lado;
        *wpx = (int)ceil(lado * w / h);
    }
    if (*wpx < 1) *wpx = 1;
    if (*hpx < 1) *hpx = 1;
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
    // Si el nodo raíz declara un /Count válido, lo usamos en O(1) para abrir
    // sin recorrer todo el árbol (clave en documentos de 1 M de páginas); cada
    // petición posterior resuelve la página con pdf_pagina (que conserva su
    // propia caché LRU y su índice si hace falta).
    Arbol *arbol = NULL;
    const PdfObj *raiz = pdf_raiz_paginas(doc);
    int n = 0;
    const PdfObj *cuenta_obj = raiz ? pdf_dict_get(raiz, "Count") : NULL;
    double cuenta_d = cuenta_obj ? pdf_num(cuenta_obj, 0.0) : 0.0;
    if (cuenta_d >= 1.0 && cuenta_d <= 2.0e9 && isfinite(cuenta_d)) {
        n = (int)cuenta_d;
    } else {
        if (!raiz) raiz = pdf_catalogo(doc);
        if (raiz && arbol_abrir(doc, raiz, &arbol) == A_OK) {
            n = arbol_paginas(arbol);
        } else {
            arbol = NULL;  // arbol_abrir ya lo deja a NULL y libera lo suyo al fallar
            n = pdf_paginas(doc);
        }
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
        Rect caja = rect_vacio();  // caja visible en puntos (/UserUnit ya aplicado)
        int rotacion = 0;
        double userunit = 1;
        PdfPagina *pag = NULL;
        if (arbol) {
            Hoja hoja;
            memset(&hoja, 0, sizeof hoja);
            AEstado pe = arbol_pagina(arbol, p - 1, &hoja);
            if (pe != A_OK) {
                evento_error("pagina", p, mensaje_estado(pe));
                fallos++;
                continue;
            }
            Rect u = hoja.crop;  // /CropBox ∩ /MediaBox, en unidades de usuario
            if (rect_vacio_p(u)) u = hoja.caja;
            rotacion = hoja.rotacion;
            userunit = hoja.userunit;
            if (!isfinite(userunit) || userunit <= 0) userunit = 1;
            // /UserUnit, una sola vez: el índice lo da aparte de la caja.
            caja = (Rect){u.x0 * userunit, u.y0 * userunit, u.x1 * userunit, u.y1 * userunit};
            // El dibujo necesita contenido y recursos, que solo da PdfPagina.
            pag = pdf_pagina(doc, p);
            if (!pag) {
                evento_error("pagina", p, "no se pudo abrir la página para dibujar");
                fallos++;
                continue;
            }
        } else {
            // pdf.h numera las páginas desde 1, igual que la arena, y
            // pdf_pagina_caja ya aplica /UserUnit: aquí no se multiplica otra vez.
            pag = pdf_pagina(doc, p);
            if (!pag) {
                evento_error("pagina", p, "no se pudo abrir la página");
                fallos++;
                continue;
            }
            caja = pdf_pagina_caja(pag);
            rotacion = pdf_pagina_rotacion(pag);
            userunit = pdf_pagina_userunit(pag);
        }
        // Localizar la página en un documento de 1 M de niveles puede tardar:
        // si llegó una señal mientras, no se empieza a dibujar.
        if (senal_recibida) {
            pdf_pagina_libre(pag);
            arbol_cerrar(arbol);
            pdf_cerrar(doc);
            return codigo_senal();
        }

        double w = caja.x1 - caja.x0, h = caja.y1 - caja.y0;
        if (!isfinite(w) || !isfinite(h) || w <= 0 || h <= 0) {
            caja = (Rect){0, 0, 612, 792};
            w = 612;
            h = 792;
        }
        if (!isfinite(userunit) || userunit <= 0) userunit = 1;
        rotacion = ((rotacion % 360) + 360) % 360;
        if (rotacion == 90 || rotacion == 270) {
            double aux = w;
            w = h;
            h = aux;
        }
        int wpx, hpx;
        dimensiones_lienzo(w, h, lado, &wpx, &hpx);
        if ((long long)wpx * hpx > 268435456) {  // 256 Mpx: con más no hay dibujo digno
            evento_error("pagina", p, "la página pide demasiados píxeles para este lado");
            pdf_pagina_libre(pag);
            fallos++;
            continue;
        }

        // Lienzo transparente: el blanco del papel lo pone lienzo_a_rgb al
        // volcar, así que una página sin contenido sale blanca.
        Lienzo *lienzo = lienzo_nuevo(wpx, hpx);
        if (!lienzo) {
            evento_error("pagina", p, mensaje_estado(A_ERR_MEMORIA));
            pdf_pagina_libre(pag);
            fallos++;
            continue;
        }
        Pool *pool = pool_nuevo(0);  // todos los núcleos (respeta ANACLETO_HILOS)
        Dispositivo *disp = pool ? dispositivo_nuevo(lienzo, pool) : NULL;
        if (!disp) {
            evento_error("pagina", p, mensaje_estado(A_ERR_MEMORIA));
            pool_libre(pool);
            lienzo_libre(lienzo);
            pdf_pagina_libre(pag);
            fallos++;
            continue;
        }
        dispositivo_documento(disp, doc);
        dispositivo_matriz(disp, matriz_pagina(caja, rotacion, (double)lado / (w > h ? w : h),
                                              userunit));
        AEstado dibujo = contenido_ejecutar(doc, pag, disp, disp);
        double tiempo = ahora() - t;
        dispositivo_libre(disp);  // no libera el lienzo, que es de la página
        pool_libre(pool);
        pdf_pagina_libre(pag);
        if (senal_recibida) {
            lienzo_libre(lienzo);
            arbol_cerrar(arbol);
            pdf_cerrar(doc);
            return codigo_senal();
        }
        if (dibujo != A_OK) {
            evento_error("pagina", p, mensaje_estado(dibujo));
            lienzo_libre(lienzo);
            fallos++;
            continue;
        }
        evento_pagina(p, tiempo, w, h, wpx, hpx);
        // La tabla de fases se vuelca al terminar cada página (si
        // ANACLETO_TRAZA): así se ve lo medido aunque la siguiente se corte
        // por tiempo.
        perfil_fin();
        perfil_reinicia();

        // Volcado fuera de la medición: RGB compuesto sobre blanco y PPM
        // atómico (temporal + rename dentro de ppm_escribir).
        char ruta[4096];
        ruta_ppm(ruta, sizeof ruta, prefijo, p);
        const char *motivo = NULL;
        uint8_t *rgb = a_malloc((size_t)wpx * (size_t)hpx * 3);
        if (rgb) {
            lienzo_a_rgb(lienzo, rgb);
            if (ppm_escribir(ruta, rgb, wpx, hpx) != 0) motivo = "no se pudo escribir el PPM";
            free(rgb);
        } else {
            motivo = mensaje_estado(A_ERR_MEMORIA);
        }
        lienzo_libre(lienzo);
        if (senal_recibida) {
            arbol_cerrar(arbol);
            pdf_cerrar(doc);
            return codigo_senal();
        }
        if (motivo) {
            evento_error("pagina", p, motivo);
            fallos++;
        }
    }
    arbol_cerrar(arbol);
    pdf_cerrar(doc);
    if (senal_recibida) return codigo_senal();
    return fallos ? 1 : 0;
}
