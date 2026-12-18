// Árbol de páginas de un PDF: recorrido iterativo, herencia de atributos e índice.
//
// Módulo de Anacleto pensado para el monstruo `infinito`: 1.000.000 de páginas en
// una cadena degenerada de nodos /Pages, con /MediaBox, /Rotate y demás heredados
// de nodos que pueden estar miles de niveles por encima. El recorrido usa una pila
// propia (nunca la del proceso) y no se fía de /Count: cuenta hojas.
//
// Tras el recorrido inicial, el índice guarda por página el objeto /Page y un
// identificador de atributos heredados ya resueltos; pedir la página n es O(1).
//
// Nota de integración: pdf.h no expone el catálogo ni la raíz del árbol, así que
// arbol_abrir recibe la raíz como argumento (vale el catálogo o el propio /Pages).
#ifndef ARBOL_H
#define ARBOL_H

#include "anacleto.h"
#include "pdf.h"

typedef struct Arbol Arbol;

// Atributos efectivos de una página, con la herencia del árbol ya aplicada.
typedef struct {
    const PdfObj *pagina;    // diccionario /Page de la página
    const PdfObj *recursos;  // /Resources heredado, o NULL
    Rect caja;               // /MediaBox efectiva, normalizada (x0<=x1, y0<=y1)
    Rect crop;               // /CropBox efectiva recortada a caja (o caja si no hay)
    int rotacion;            // /Rotate normalizado a 0, 90, 180 o 270
    double userunit;         // /UserUnit efectivo (1 si no hay)
} Hoja;

// Recorre el árbol de `d` desde `raiz` y construye el índice. `raiz` puede ser el
// catálogo (se baja a su /Pages) o directamente el nodo /Pages; también vale una
// página suelta. Devuelve A_ERR_FORMATO si no hay raíz, A_ERR_MEMORIA si no cabe.
//
// Solo usa pdf_resolver, pdf_dict_get, pdf_array_get, pdf_array_len y pdf_num: se
// apoya en que pdf_dict_get devuelva NULL fuera de un diccionario y pdf_array_len
// valga 0 fuera de un array, y en que los punteros de objeto sean estables.
AEstado arbol_abrir(PdfDoc *d, const PdfObj *raiz, Arbol **a);

// Número de páginas contadas de verdad (0 si `a` es NULL).
int arbol_paginas(const Arbol *a);

// Hoja n, con n de 0 a arbol_paginas()-1. Devuelve A_ERR_PAGINA fuera de rango.
AEstado arbol_pagina(Arbol *a, int n, Hoja *h);

// Libera el árbol. No cierra el documento.
void arbol_cerrar(Arbol *a);

#endif  // ARBOL_H
