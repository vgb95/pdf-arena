// pdf.h: núcleo del documento PDF de Anacleto.
//
// Abre el fichero con mmap y nunca lo copia entero: los PDF de la arena llegan a
// gigabytes y solo se leen los trozos que se piden. Resuelve objetos por la tabla
// xref (clásica, en flujo o encadenada por /Prev), repara lo básico si la tabla
// está rota, decodifica los filtros habituales y da acceso a las páginas.
//
// pdf_pagina recorre el árbol de páginas desde la raíz cada vez que se pide una
// página (vía simple, sin índice): es lo razonable para documentos normales.
// Para documentos con muchísimas páginas, arbol.h construye el índice una sola
// vez y lo consulta.
//
// Convenios:
// - Las referencias indirectas se devuelven tal cual por pdf_dict_get /
//   pdf_array_get salvo que el campo se resuelva al vuelo: ambas siguen una
//   referencia y devuelven el objeto final (o NULL si no existe).
// - pdf_resolver devuelve NULL si la referencia no se puede resolver; los
//   accesores toleran NULL (pdf_tipo(NULL) es PDF_NULL).
// - Los punteros devueltos son propiedad del documento y solo valen hasta
//   pdf_cerrar. Lo que devuelve pdf_pagina_contenido o pdf_stream con datos
//   decodificados lo libera quien llama con free().
#ifndef ANACLETO_PDF_H
#define ANACLETO_PDF_H

#include "anacleto.h"

typedef struct PdfDoc PdfDoc;
typedef struct PdfObj PdfObj;
typedef struct PdfPagina PdfPagina;

// ------------------------------------------------------------------ documento

// Abre `ruta` y deja el documento en *doc (NULL si falla).
AEstado pdf_abrir(const char *ruta, PdfDoc **doc);

// Cierra el documento y libera todo lo suyo. Las páginas abiertas con
// pdf_pagina deben haberse liberado antes con pdf_pagina_libre.
void pdf_cerrar(PdfDoc *d);

// Catálogo (/Root) ya resuelto, o NULL si no hay.
const PdfObj *pdf_catalogo(const PdfDoc *d);

// /Pages del catálogo, ya resuelto, o NULL si no hay.
const PdfObj *pdf_raiz_paginas(const PdfDoc *d);

// Número de páginas contadas recorriendo el árbol (0 si no hay documento).
int pdf_paginas(const PdfDoc *d);

// Página n contada desde 1 (la primera página es la 1). NULL si no existe.
// Recorre el árbol desde la raíz: para documentos con muchísimas páginas,
// arbol.h es la vía con índice.
PdfPagina *pdf_pagina(PdfDoc *d, int n);

// Libera una página (no toca el documento).
void pdf_pagina_libre(PdfPagina *p);

// /MediaBox ∩ /CropBox, normalizada, con /UserUnit aplicado.
Rect pdf_pagina_caja(const PdfPagina *p);

// /Rotate normalizado a 0, 90, 180 o 270.
int pdf_pagina_rotacion(const PdfPagina *p);

// /UserUnit efectivo (1 si no hay).
double pdf_pagina_userunit(const PdfPagina *p);

// /Resources heredado, ya resuelto, o NULL.
const PdfObj *pdf_pagina_recursos(const PdfPagina *p);

// Diccionario /Page de la página ya resuelto, o NULL.
const PdfObj *pdf_pagina_dict(const PdfPagina *p);

// Contenido de la página decodificado y concatenado (si /Contents es un
// array, las partes se separan con un salto de línea). Nunca es NULL salvo
// falta de memoria; *n recibe el tamaño. Lo libera quien llama con free().
uint8_t *pdf_pagina_contenido(const PdfPagina *p, size_t *n);

// ------------------------------------------------------------------ objetos

// Sigue una referencia indirecta hasta el objeto final. NULL si `o` es NULL o
// si la referencia no existe. Si `o` no es una referencia se devuelve tal cual.
const PdfObj *pdf_resolver(const PdfDoc *d, const PdfObj *o);

// Tipo de objeto. PDF_DICT es un alias de PDF_DIC.
typedef enum {
    PDF_NULL = 0,
    PDF_BOOL,
    PDF_NUM,
    PDF_NOMBRE,
    PDF_CADENA,
    PDF_ARRAY,
    PDF_DIC,
    PDF_STREAM,
    PDF_REF,
    PDF_DICT = PDF_DIC,  // nombre alternativo de PDF_DIC
} PdfTipo;

int pdf_tipo(const PdfObj *o);

double pdf_num(const PdfObj *o, double por_defecto);
int pdf_bool(const PdfObj *o, int por_defecto);

// Nombre como bytes (sin la barra inicial); terminado en cero. NULL si no es
// un nombre.
const char *pdf_nombre(const PdfObj *o);

// Cadena como bytes y su longitud. NULL si no es una cadena.
const uint8_t *pdf_cadena(const PdfObj *o, size_t *n);

int pdf_array_len(const PdfObj *o);

// Elemento i del array (sigue referencias). NULL fuera de rango.
const PdfObj *pdf_array_get(const PdfObj *o, int i);

// Valor de `clave` en el diccionario (o en el diccionario de un flujo),
// siguiendo referencias. NULL si no está.
const PdfObj *pdf_dict_get(const PdfObj *o, const char *clave);

// i-ésimo par del diccionario (o del de un flujo), en el orden en que se leyó:
// devuelve 1 y deja en *clave (terminada en cero) y *valor (SIN resolver
// referencias) el par; 0 si no hay tal índice.
int pdf_dict_en(const PdfObj *o, int i, const char **clave, const PdfObj **valor);

// Datos de un flujo ya decodificados. DCTDecode y JPXDecode se devuelven en
// bruto (decide quien dibuja). Lo libera quien llama con free().
uint8_t *pdf_stream(const PdfObj *o, size_t *n);

// Puntero directo (sin copiar ni descomprimir) a los bytes en bruto del flujo
// dentro del mmap del documento; vive hasta pdf_cerrar. NULL si no es flujo.
const uint8_t *pdf_stream_crudo(const PdfObj *o, size_t *n);

// Decodifica un flujo CCITT Fax (T.4 Grupo 3 1D/2D y T.6 Grupo 4) con sus
// parámetros explícitos. Devuelve 1 si tuvo éxito, 0 si falla o los parámetros
// son inválidos. La salida se devuelve en *out (liberar con free()).
int pdf_decodificar_ccitt(const uint8_t *src, size_t n, int K, int columnas,
                          int filas, int negro1, int con_eol, int alinear,
                          int eob, uint8_t **out, size_t *out_n);

#endif  // ANACLETO_PDF_H
