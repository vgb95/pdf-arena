// Adaptador de Quijote para la arena, usando su API en C (quijote_api.h). Protocolo: ver ../comun.h.
// Se compila con `medir/arena.py compilar` (ver CMakeLists.txt de esta carpeta).
#include "quijote_api.h"
#include "comun.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int guardar_ppm(const qjt_page *p, const char *prefijo, int n) {
    char ruta[4096];
    if (strlen(prefijo) + 24 >= sizeof ruta) return 0;
    ruta_ppm(ruta, sizeof ruta, prefijo, n);
    FILE *f = fopen(ruta, "wb");
    if (!f) return 0;
    size_t bytes = (size_t)p->w * (size_t)p->h * 3;
    int ok = fprintf(f, "P6\n%d %d\n255\n", p->w, p->h) > 0 && fwrite(p->rgb, 1, bytes, f) == bytes;
    return !fclose(f) && ok;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "uso: %s FICHERO LADO_PX PREFIJO PAGINA [PAGINA...]\n", argv[0]);
        return 2;
    }
    const char *ruta = argv[1], *prefijo = argv[3];
    long lado = strtol(argv[2], NULL, 10);
    if (lado <= 0 || lado > QJT_MAX_LADO) {
        fprintf(stderr, "quijote: el lado debe estar entre 1 y %d\n", QJT_MAX_LADO);
        return 2;
    }
    qjt_set_trace(getenv("QUIJOTE_TRAZA") != NULL);

    char version[64], err[512] = "";
    evento_motor("Quijote", qjt_version(version, sizeof version));

    double t = ahora();
    int paginas = 0;
    qjt_doc *doc = qjt_open(ruta, &paginas, err, sizeof err);
    if (!doc) {
        evento_error("abrir", 0, err[0] ? err : "no se pudo abrir el PDF");
        return 1;
    }
    evento_abrir(ahora() - t, paginas);

    int errores = 0;
    for (int i = 4; i < argc; i++) {
        long pedida = strtol(argv[i], NULL, 10);
        int n = pedida > 0 && pedida <= INT_MAX ? (int)pedida : 0;
        if (n < 1 || n > paginas) {
            evento_error("pagina", n, "la página no existe");
            errores++;
            continue;
        }
        t = ahora();
        qjt_page pg;
        if (!qjt_render_page(doc, n - 1, (int)lado, i + 1 < argc, &pg, err, sizeof err)) {
            evento_error("pagina", n, err[0] ? err : "error al dibujar la página");
            errores++;
            continue;
        }
        double s = ahora() - t;
        if (!guardar_ppm(&pg, prefijo, n)) {
            evento_error("pagina", n, "no se pudo escribir el PPM");
            errores++;
        } else
            evento_pagina(n, s, pg.wpt, pg.hpt, pg.w, pg.h);
    }
    qjt_close(doc);
    return errores != 0;
}
