// dispositivo.h: la vtable de dibujo que consume el intérprete de contenido.
//
// Conecta el intérprete con el rasterizador (raster.h), los sombreados
// (sombra.h), los patrones (patron.h), las imágenes (imagen.h), los grupos de
// transparencia (trans.h), las fuentes (fuente.h) y el reparto en hilos
// (hilos.h).
//
// DispositivoAnacleto (definida en dispositivo.c) guarda:
//   - el lienzo de la página y el lienzo de destino actual, que puede ser el de
//     un grupo aislado;
//   - el origen del destino en espacio de dispositivo: los lienzos de grupo son
//     más pequeños que la página y sus píxeles se cuentan desde su esquina;
//   - la pila de estado paralela a la del intérprete (matriz, recorte, colores,
//     grosor, guion, opacidad, fuente, tamaño y modo de render);
//   - la pila de grupos abiertos, cada uno con su modo de fusión, su máscara
//     suave y su caja;
//   - una reserva de lienzos de grupo reutilizables con la zona sucia de cada
//     uno: el fractal abre 12 M de grupos y no se puede asignar ni limpiar una
//     página entera por grupo;
//   - una caché de texturas de grupos repetidos: si el mismo grupo vuelve a
//     pedirse con un tamaño igual o menor, se compone la textura guardada en
//     vez de reinterpretar su contenido (ver la sección de texturas);
//   - una arena de guiones: al fijar un guion se copia y no se libera hasta
//     destruir el dispositivo, así q/Q son copias de valores.
//
// El recorte preciso vive en la pila del rasterizador, por lienzo. Al entrar en
// un grupo se hereda la caja del recorte, no su forma exacta.
//
// Máscaras suaves (/SMask): el formulario /G se pinta en un lienzo de la reserva
// del mismo tamaño que el del grupo y se guarda como un canal gris que
// trans_componer aplica al cerrar. El valor es la luminancia del color
// premultiplicado, 0,3 R + 0,59 G + 0,11 B (con /S /Alpha, el alfa). Los pesos
// suman 1, así que sobre un color premultiplicado la fórmula ya lleva el alfa.
// Límites: el formulario se ajusta al grupo con su /BBox (no se conoce la CTM
// con que se aplicó la máscara, así que un grupo girado o torcido sale
// aproximado); su /Group no se abre (ni /CS ni /I); una /SMask que sea imagen no
// se aplica; y si no se puede pintar, el grupo se compone sin máscara.
#ifndef ANACLETO_DISPOSITIVO_H
#define ANACLETO_DISPOSITIVO_H

#include "anacleto.h"
#include "contenido.h"
#include "fuente.h"
#include "hilos.h"
#include "imagen.h"
#include "patron.h"
#include "raster.h"

// Implementación de la vtable Dispositivo de contenido.h. Es opaca: se crea
// con dispositivo_nuevo y se destruye con dispositivo_libre.
typedef struct DispositivoAnacleto DispositivoAnacleto;

// Crea un dispositivo que dibuja sobre `lienzo` y, si `pool` no es NULL,
// reparte el rasterizado de las formas grandes en bandas de filas entre los
// núcleos del pool. No toma posesión del lienzo.
// Devuelve NULL si no hay memoria.
Dispositivo *dispositivo_nuevo(Lienzo *lienzo, Pool *pool);

// Libera el dispositivo, sus pilas y su reserva de lienzos de grupo.
// No libera el lienzo de la página ni los de grupos abiertos sin cerrar.
void dispositivo_libre(Dispositivo *d);

// Fija el documento del que se leen las imágenes y los sombreados. Sin él,
// imagen, sombreado y máscaras suaves no dibujan nada.
void dispositivo_documento(Dispositivo *d, PdfDoc *doc);

// Reinicia el dispositivo para dibujar otra página sobre `lienzo` conservando
// las cachés (fuentes, sombras, patrones, DAG de patrones y texturas) y la
// reserva de lienzos. Así un documento de muchas páginas reutiliza el mismo
// Pool y la misma memoria página tras página.
void dispositivo_reiniciar(Dispositivo *d, Lienzo *lienzo);

// Concatena `m` a la matriz actual (cm).
void dispositivo_matriz(Dispositivo *d, Matriz m);

// Interseca el recorte actual del dispositivo con el rectángulo `r` (en
// espacio de usuario actual). Usado p. ej. para aislar anotaciones /AP.
void dispositivo_recortar_rect(Dispositivo *d, Rect r);

// q y Q: guarda o restaura el estado, incluido el recorte del rasterizador.
void dispositivo_guardar(Dispositivo *d);
void dispositivo_restaurar(Dispositivo *d);

// Fijan el estado que usan las entradas de la vtable que no lo llevan como
// argumento. Los colores van sin premultiplicar y con alfa en [0,1].
void dispositivo_color_relleno(Dispositivo *d, Color c);
void dispositivo_color_trazo(Dispositivo *d, Color c);
void dispositivo_grosor(Dispositivo *d, double grosor);
void dispositivo_guion(Dispositivo *d, const double *guion, int n, double fase);
void dispositivo_opacidad(Dispositivo *d, double relleno, double trazo);
void dispositivo_fuente(Dispositivo *d, Fuente *f, double tamano);
void dispositivo_modo_render(Dispositivo *d, int modo);
// Marca si el siguiente grupo_inicio() debe tratarse como grupo knockout (/K true).
void dispositivo_siguiente_grupo_knockout(DispositivoAnacleto *d, int k);

#ifdef ANACLETO_PRUEBAS
// Veces que un grupo reutilizó una textura cacheada en vez de reinterpretar su
// contenido. Sirve para comprobar con un Form repetido que la caché funciona.
unsigned long dispositivo_texturas_reutilizadas(const Dispositivo *d);
#endif

#endif  // ANACLETO_DISPOSITIVO_H
