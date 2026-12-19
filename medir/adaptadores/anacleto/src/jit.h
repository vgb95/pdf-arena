// Compilador JIT de funciones PostScript tipo 4 (calculadoras de pila) de Anacleto.
//
// La interfaz es mínima: compilar un flujo de bytes, evaluarlo con unas entradas y
// liberarlo. En las arquitecturas sin compilador nativo (todo menos ARM64 y x86-64)
// jit_disponible() devuelve 0 y jit_compilar() devuelve NULL: el llamador usa
// jit_interpretar(), el intérprete de respaldo, que existe en todas.
#ifndef ANACLETO_JIT_H
#define ANACLETO_JIT_H

#include <stddef.h>
#include <stdint.h>

typedef struct JitFunc JitFunc;

// Compila el flujo de una función tipo 4. Devuelve NULL si no se puede compilar
// (código inválido, arquitectura sin backend, presupuesto agotado o verificación
// fallida). El flujo es del llamador: no se retiene ni se modifica.
JitFunc *jit_compilar(const uint8_t *codigo, size_t n);

// Evalúa la función compilada: nin valores de entrada y nout de salida.
// Devuelve 0 si va bien y -1 si la pila desborda, falta o f sobra.
int jit_eval(JitFunc *f, const double *entrada, int nin, double *salida, int nout);

// Evalúa `n` puntos de forma contigua (in[i*nin..], out[i*nout..]). Devuelve 0
// si va bien y -1 si alguno falla. Permite rutas SIMD por lotes cuando aplica.
int jit_eval_lote(JitFunc *f, const double *entrada, int nin, double *salida, int nout, int n);

// 1 si la función compilada dispone de ruta vectorizada por lotes.
int jit_tiene_lote(const JitFunc *f);

// Libera la función compilada (y su memoria ejecutable).
void jit_libre(JitFunc *f);

// 1 si esta arquitectura tiene compilador nativo, 0 si solo hay intérprete.
int jit_disponible(void);

// Evalúa el flujo con el intérprete de respaldo, con la misma convención de
// resultado que jit_eval. Existe en todas las compilaciones: el dispositivo la
// usa cuando jit_compilar() no da código.
int jit_interpretar(const uint8_t *codigo, size_t n, const double *entrada, int nin,
                    double *salida, int nout);

#ifdef ANACLETO_PRUEBAS
// Solo para las pruebas: número de tramos repetidos que se compilaron como bucle.
int jit_bucles(const JitFunc *f);
#endif

#endif  // ANACLETO_JIT_H
