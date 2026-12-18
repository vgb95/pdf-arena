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

#ifdef ANACLETO_PRUEBAS
// Solo para las pruebas: copia una repetición LZ77 con el camino rápido del
// inflador. 'd' ya tiene 'dist' bytes válidos delante; 'pos' es la posición de
// 'd' dentro del tramo y 'previa' la ventana de 32 KB (solo se usa si la copia
// cruza el inicio del tramo).
void anacleto_copiar(uint8_t *d, unsigned dist, unsigned largo, uint64_t pos, const uint8_t *previa);
#endif

#endif  // ANACLETO_INFLAR_H
