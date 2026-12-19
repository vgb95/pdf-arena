// Adaptador de ONLYOFFICE: su motor de PDF (PdfFile, con el rasterizador de su librería graphics), el mismo
// que usan las aplicaciones de escritorio y, compilado a WebAssembly, el visor de ONLYOFFICE Docs.
// Protocolo: ver comun.h.
//
// Se enlaza con las librerías oficiales del paquete de ONLYOFFICE Desktop Editors para Mac (firmadas por
// Ascensio System), con las cabeceras de su repositorio core en la etiqueta de esa compilación. Lo prepara
// `medir/arena.py compilar` (ver ONLYOFFICE_VERSION).
//
// Como su visor (IOfficeDrawingFile::ConvertToPixels), dibuja la página entera en un mapa de bits. Las fuentes
// se cargan como en la aplicación de escritorio: la lista de fuentes instaladas (GetSetupFontFiles), una vez,
// antes de abrir el documento.
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "DesktopEditor/graphics/pro/Fonts.h"
#include "DesktopEditor/graphics/pro/officedrawingfile.h"
#include "PdfFile/PdfFile.h"
#include "comun.h"

#ifndef ONLYOFFICE_VERSION
#define ONLYOFFICE_VERSION "?"
#endif

static std::wstring ancho(const char *s) {
    std::wstring r;
    size_t n = mbstowcs(nullptr, s, 0);
    if (n == (size_t)-1) { while (*s) r += (wchar_t)(unsigned char)*s++; return r; }
    r.resize(n);
    mbstowcs(&r[0], s, n);
    return r;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "uso: %s FICHERO LADO_PX PREFIJO PAGINA [PAGINA...]\n", argv[0]);
        return 2;
    }
    setlocale(LC_ALL, "");
    const char *fichero = argv[1], *prefijo = argv[3];
    int lado = atoi(argv[2]);
    evento_motor("ONLYOFFICE", ONLYOFFICE_VERSION);

    NSFonts::IApplicationFonts *fuentes = NSFonts::NSApplication::Create();
    std::vector<std::wstring> ficheros = fuentes->GetSetupFontFiles();
    fuentes->InitializeFromArrayFiles(ficheros);

    double t = ahora();
    CPdfFile *pdf = new CPdfFile(fuentes);
    if (!pdf->LoadFromFile(ancho(fichero))) { evento_error("abrir", 0, "LoadFromFile falla"); return 1; }
    int n = pdf->GetPagesCount();
    evento_abrir(ahora() - t, n);

    int fallos = 0;
    for (int i = 4; i < argc; i++) {
        int p = atoi(argv[i]);
        if (p < 1 || p > n) { evento_error("pagina", p, "la página no existe"); fallos++; continue; }
        t = ahora();
        double w = 0, h = 0, dx = 72, dy = 72;
        pdf->GetPageInfo(p - 1, &w, &h, &dx, &dy);
        // En PDF, GetPageInfo da el tamaño en píxeles a dx ppp: en puntos, w * 72 / dx.
        double wpt = w * 72.0 / dx, hpt = h * 72.0 / dy;
        int wpx, hpx;
        encajar(wpt, hpt, lado, &wpx, &hpx);
        unsigned char *px = pdf->ConvertToPixels(p - 1, wpx, hpx, true);
        if (!px) { evento_error("pagina", p, "ConvertToPixels no devuelve imagen"); fallos++; continue; }
        evento_pagina(p, ahora() - t, wpt, hpt, wpx, hpx);

        // RGBA, de arriba abajo.
        char ruta[4096];
        ruta_ppm(ruta, sizeof ruta, prefijo, p);
        FILE *f = fopen(ruta, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", wpx, hpx);
            std::vector<unsigned char> fila(3 * (size_t)wpx);
            for (int y = 0; y < hpx; y++) {
                const unsigned char *s = px + 4 * (size_t)wpx * y;
                for (int x = 0; x < wpx; x++) memcpy(&fila[3 * x], s + 4 * x, 3);
                fwrite(fila.data(), 1, fila.size(), f);
            }
            fclose(f);
        }
        delete[] px;
    }
    return fallos ? 1 : 0;
}
