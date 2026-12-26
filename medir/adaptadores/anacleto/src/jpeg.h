// Decodificador JPEG (DCTDecode) de Anacleto.
//
// Entrega RGB de 8 bits por filas, de modo que una imagen DCTDecode enorme se
// decodifica sin guardarla entera. Los datos de entrada no se copian: el
// llamante debe mantenerlos vivos mientras dure el Jpeg.
#ifndef ANACLETO_JPEG_H
#define ANACLETO_JPEG_H

#include <stddef.h>
#include <stdint.h>

typedef struct Jpeg Jpeg;

// Callback de consumo: recibe una fila RGB (ancho*3 bytes) y su número.
// Devuelve 0 para seguir y distinto de 0 para parar.
typedef int (*JpegConsumo)(void *contexto, int fila, const uint8_t *rgb);

// Analiza la cabecera del JPEG. Devuelve NULL si no es válido o no se soporta.
// No decodifica nada todavía.
Jpeg *jpeg_abrir(const uint8_t *datos, size_t n);

int jpeg_ancho(const Jpeg *j);
int jpeg_alto(const Jpeg *j);
int jpeg_componentes(const Jpeg *j);

// Decodifica y escribe las filas [y0, y1) en rgb (y1-y0 filas de ancho*3
// bytes). Solo se puede avanzar: y0 debe ser mayor o igual que la última fila
// ya entregada. Devuelve las filas escritas o -1 si hay error.
int jpeg_filas(Jpeg *j, int y0, int y1, uint8_t *rgb);

// Igual que jpeg_filas, pero para un JPEG de 4 componentes escribe filas crudas
// CMYK (ancho*4 bytes) sin invertir la convención de Adobe, de modo que el
// llamante pueda aplicar /Decode de PDF antes de convertir a RGB. En YCCK
// (APP14 transformación 2) convierte YCbCr->RGB y emite (255-R, 255-G, 255-B, K).
// Devuelve las filas escritas o -1 si no tiene 4 componentes o hay error.
int jpeg_filas_cmyk(Jpeg *j, int y0, int y1, uint8_t *cmyk);

// Igual que jpeg_filas, pero entregando cada fila al callback en orden.
// Devuelve las filas entregadas o -1 si hay error.
int jpeg_consumir(Jpeg *j, JpegConsumo consumo, void *contexto);

// Variante completa para pruebas: reserva el RGB entero (*rgb es de free()).
// No sirve si ya se han entregado filas antes. Devuelve 0 o -1.
int jpeg_decodificar(Jpeg *j, uint8_t **rgb, int *ancho, int *alto);

void jpeg_libre(Jpeg *j);

#ifdef ANACLETO_PRUEBAS
// Solo para las pruebas: fuerza la ruta NEON (1) o la escalar (0) para
// compararlas. Sin NEON en el destino no hace nada.
void jpeg_ruta_neon(int activo);

// Solo para las pruebas: aplica la IDCT a un bloque 8x8 con la ruta activa.
// `cuant` va en orden natural, como la de un DQT, y `dst` tiene `stride`
// bytes por fila.
void jpeg_prueba_idct(const int16_t *coef, const uint16_t *cuant, uint8_t *dst,
                      int stride);
#endif

#endif  // ANACLETO_JPEG_H
