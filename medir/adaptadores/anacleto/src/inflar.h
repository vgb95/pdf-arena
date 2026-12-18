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

// Igual, repartiendo el trabajo en 'hilos' hilos cuando el stream es grande.
// Da exactamente el mismo resultado que inflar().
ptrdiff_t inflar_paralelo(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, int crudo, int hilos);

#endif  // ANACLETO_INFLAR_H
