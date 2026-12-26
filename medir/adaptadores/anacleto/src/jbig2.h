#ifndef ANACLETO_JBIG2_H
#define ANACLETO_JBIG2_H

#include "anacleto.h"

#include <stddef.h>
#include <stdint.h>

// Decodifica un flujo PDF /JBIG2Decode (con /DecodeParms /JBIG2Globals opcional).
// Salida: bitmap de 1 bit empaquetado MSB-first, stride = (w + 7) / 8 bytes por fila,
// con bits de relleno sin usar en el último byte de cada fila puestos a 0.
// Polaridad: convención de página ITU-T T.88 (0 = blanco, 1 = negro).
// Nota para integración PDF: /DeviceGray con /Decode [0 1] por defecto (igual que
// CCITTFaxDecode con BlackIs1=false en pdf.c) espera 0 = negro y 1 = blanco, así
// que quien conecte jbig2_decodificar en pdf.c debe invertir cada byte (~b) antes
// de pasarlo a imagen.c.
// Reserva *out_datos (quien llama lo libera con free()).
AEstado jbig2_decodificar(const uint8_t *datos, size_t n,
                          const uint8_t *globales, size_t n_globales,
                          uint8_t **out_datos, int *out_w, int *out_h,
                          int *out_stride);

#endif  // ANACLETO_JBIG2_H
