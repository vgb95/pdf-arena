#ifndef ANACLETO_JPX_H
#define ANACLETO_JPX_H

#include "anacleto.h"

#include <stddef.h>
#include <stdint.h>

// Decodifica un flujo PDF /JPXDecode (contenedor JP2 o codestream J2K FF 4F).
// Salida: muestras intercaladas de 8 bits: 1=Gray, 3=RGB, 4=CMYK.
// El llamante libera *out_datos con free().
AEstado jpx_decodificar(const uint8_t *datos, size_t n,
                        uint8_t **out_datos, int *out_w, int *out_h,
                        int *out_comp);

// Igual que jpx_decodificar(), pero omite la expansión de paleta JP2 (pclr)
// y devuelve índices enteros crudos 0..(2^bpc - 1) sin reescalar a 0..255.
// Pensada para imágenes PDF cuyo diccionario declara /ColorSpace [/Indexed ...].
AEstado jpx_decodificar_crudo(const uint8_t *datos, size_t n,
                              uint8_t **out_datos, int *out_w, int *out_h,
                              int *out_comp);

#endif  // ANACLETO_JPX_H
