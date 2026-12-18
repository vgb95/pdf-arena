// ppm.h: imágenes PPM (P6) de Anacleto, para el arnés y las pruebas.
//
// La escritura es atómica: se vuelca a un temporal en el mismo directorio y se
// renombra al final, así que un fallo (o una señal) a mitad no deja un PPM a
// medias en el destino. La lectura tolera espacios y comentarios en la
// cabecera y solo admite P6 de 8 bits por componente (máximo 255).
#ifndef ANACLETO_PPM_H
#define ANACLETO_PPM_H

#include <stddef.h>
#include <stdint.h>

// Escribe 'rgb' (ancho*alto*3 bytes entrelazados, fila a fila) como PPM P6 en
// 'ruta'. Devuelve 0, o -1 si no se pudo escribir (sin dejar nada en 'ruta').
int ppm_escribir(const char *ruta, const uint8_t *rgb, int ancho, int alto);

// Igual, pero en memoria: deja en *datos (de malloc, lo libera el llamante) el
// PPM completo y en *n su tamaño. Si falla, *datos queda a NULL. Devuelve 0 o -1.
int ppm_escribir_buffer(uint8_t **datos, size_t *n, const uint8_t *rgb, int ancho, int alto);

// Lee el PPM P6 de 'ruta'. Deja el tamaño en *ancho y *alto y el raster RGB en
// *rgb (de malloc, ancho*alto*3 bytes). Tolera espacios y comentarios ('#' hasta
// el fin de línea) entre los campos de la cabecera. Si falla, *rgb queda a NULL.
// Devuelve 0 o -1.
int ppm_leer(const char *ruta, int *ancho, int *alto, uint8_t **rgb);

#endif  // ANACLETO_PPM_H
