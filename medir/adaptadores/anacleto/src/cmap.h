// Parser de CMaps PDF (Encoding de fuentes /Type0 y flujos /ToUnicode).
//
// Soporta nombres integrados (/Identity-H, /Identity-V), espacios de códigos
// mixtos de 1 a 4 bytes, cidchar/cidrange, bfchar/bfrange (incluyendo la forma
// en array y pares subrogados UTF-16BE) y /WMode. Los rangos se guardan como
// intervalos sin expandirlos, con topes estrictos de longitud y entradas.
#ifndef CMAP_H
#define CMAP_H

#include <stddef.h>
#include <stdint.h>

typedef struct CMap CMap;

// Analiza un flujo CMap o los nombres integrados "Identity-H" / "Identity-V"
// (con o sin '/' inicial). Devuelve NULL si los datos están vacíos, no son un
// CMap reconocible o falta memoria.
CMap *cmap_parse(const uint8_t *datos, size_t n);

// CMap identidad de 2 bytes con el modo de escritura indicado (0 = horizontal,
// 1 = vertical).
CMap *cmap_identidad(int wmode);

// CMap identidad de 1 byte (p. ej. /OneByteIdentityH).
CMap *cmap_identidad_1byte(int wmode);

void cmap_libre(CMap *cm);

// Modo de escritura: 0 = horizontal, 1 = vertical (0 si cm es NULL).
int cmap_wmode(const CMap *cm);

// Decodifica un código de `s[0..n)` usando codespacerange y cidchar/cidrange
// (o 2 bytes big-endian si es identidad). Devuelve 1 si el código está mapeado
// a un CID y 0 si no. Si cm != NULL, s != NULL y n > 0, *consumidos es >= 1.
int cmap_decodificar(const CMap *cm, const uint8_t *s, size_t n, uint32_t *cid_out,
                     size_t *consumidos);

// Traduce un código o CID según beginbfchar/beginbfrange (ToUnicode). Escribe
// hasta `max_uni` puntos de código Unicode en `uni_out` y devuelve cuántos
// escribió (0 si no hay mapeo o los argumentos no son válidos).
int cmap_unicode(const CMap *cm, uint32_t cid_o_cod, uint32_t *uni_out, int max_uni);

#endif  // CMAP_H
