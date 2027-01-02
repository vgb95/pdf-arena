// Interfaz del módulo de inflado de Anacleto.
#ifndef ANACLETO_INFLAR_H
#define ANACLETO_INFLAR_H

#include <stddef.h>
#include <stdint.h>

// Infla 'n' bytes de 'src' en 'dst' (capacidad 'cap').
// 'crudo' distinto de cero: DEFLATE sin cabecera ni suma de zlib.
// Devuelve los bytes escritos, o -1 si el stream es inválido, está truncado o
// no cabe en 'dst'.
ptrdiff_t inflar(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, int crudo);

// Igual que inflar(), y deja en 'consumido' (si no es NULL) los bytes de
// entrada del stream zlib/DEFLATE, con el último byte de bits incompleto
// redondeado hacia arriba y, si !crudo, la cabecera de 2 y el Adler-32 de 4.
// Modo sonda: dst == NULL y cap == 0. Decodifica en un anillo de 32 KiB
// (memoria constante) y comprueba Huffman, distancias y Adler-32. Devuelve
// >= 0 si el stream acaba bien (el total descomprimido, acotado a
// PTRDIFF_MAX) o -1 si es inválido o está truncado. Admite basura detrás.
ptrdiff_t inflar_consumido(const uint8_t *src, size_t n, uint8_t *dst,
                           size_t cap, int crudo, size_t *consumido);

// Igual que inflar(), pero si la salida alcanza 'cap' bytes antes de acabar el
// stream DEFLATE, se detiene sin error, deja *truncado = 1 (si no es NULL) y
// devuelve (ptrdiff_t)cap. Si el stream acaba dentro de 'cap', deja
// *truncado = 0 y devuelve la longitud exacta.
ptrdiff_t inflar_prefijo(const uint8_t *src, size_t n, uint8_t *dst, size_t cap,
                         int crudo, int *truncado);

// Igual, repartiendo el trabajo en 'hilos' hilos cuando el stream es grande.
// Da exactamente el mismo resultado que inflar().
ptrdiff_t inflar_paralelo(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, int crudo, int hilos);

// Infla un stream DEFLATE RGB de 8 bits (sin predictor) en paralelo usando
// búferes en anillo de tamaño fijo y reduce directamente por cajas a dst_w×dst_h,
// sin reservar nunca la imagen descomprimida completa. Devuelve 0 si tuvo éxito
// o -1 si no se pudo aplicar (y conviene usar el camino secuencial).
int inflar_paralelo_rgb8_reducir(const uint8_t *src, size_t n, int crudo, int hilos,
                                 int64_t src_w, int64_t src_h,
                                 int dst_w, int dst_h, uint8_t *out_rgb);

// Igual que inflar_paralelo_rgb8_reducir, añadiendo el predictor del PDF:
// 0/1 (ninguno), 2 (TIFF horizontal, 3 canales 8 bits) o 10..15 (PNG fila a fila).
// Descomprime por oleadas en paralelo y desfiltra secuencialmente con solo dos
// búferes de fila (sin reservar nunca la imagen completa). Devuelve 0 o -1.
int inflar_paralelo_rgb8_pred_reducir(const uint8_t *src, size_t n, int crudo, int hilos,
                                      int64_t src_w, int64_t src_h, int predictor,
                                      int dst_w, int dst_h, uint8_t *out_rgb);

#ifdef ANACLETO_PRUEBAS
// Solo para las pruebas: copia una repetición LZ77 con el camino rápido del
// inflador. 'd' ya tiene 'dist' bytes válidos delante; 'pos' es la posición de
// 'd' dentro del tramo y 'previa' la ventana de 32 KB (solo se usa si la copia
// cruza el inicio del tramo).
void anacleto_copiar(uint8_t *d, unsigned dist, unsigned largo, uint64_t pos, const uint8_t *previa);
#endif

#endif  // ANACLETO_INFLAR_H
