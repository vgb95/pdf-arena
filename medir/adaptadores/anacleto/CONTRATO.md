# Contrato de Anacleto

Reglas para todo el que escriba un módulo de Anacleto.

## Qué es

Un lector de PDF desde cero en C11, sin MuPDF, sin PDFium y sin PDFKit. Analizador,
intérprete y rasterizador propios. Su meta es la arena del repositorio: abrir y dibujar
bien los nueve PDF monstruo y ser el más rápido en cada prueba.

## Estructura

- `include/anacleto.h`: tipos base (Matriz, Punto, Rect, Color, Imagen, AEstado). No se
  cambia sin avisar al coordinador.
- `src/<modulo>.c` y `src/<modulo>.h`: un módulo por agente. El `.h` es su interfaz
  pública; lo demás es estático dentro del `.c`.
- `pruebas/test_<modulo>.c`: pruebas del módulo, un `main` que devuelve 0 si todo pasa y
  distinto de 0 si no. Sin frameworks.
- `anacleto.c`: adaptador de la arena. Lo escribe el coordinador.

## Reglas

1. **C11, sin dependencias externas.** Nada de MuPDF, PDFium, zlib, libpng ni similares.
   Todo lo que haga falta se escribe aquí.
2. **Compila sin avisos** con `cc -std=c11 -Wall -Wextra -O2 -I include -I src`.
3. **Solo se tocan los ficheros del módulo asignado.** Nada de `arena.py`, `generar.py`,
   `medir/resultados.jsonl`, `docs/` ni el PR de `vibe-pdf`.
4. **Sin menciones a otros lectores** en código, comentarios ni documentación.
5. **Generalidad**: prohibido mirar nombres de fichero, semillas o constantes de
   `generar.py` para hacer atajos. Las optimizaciones deben valer para cualquier PDF
   (subpíxel, celdas menores que el píxel, bloques repetidos, área cubierta).
6. **Rendimiento al milisegundo**: nada de asignaciones por píxel, nada de copias
   evitables, contadores de 64 bits donde el tamaño pueda desbordar, doble precisión
   donde la acumule. Cada módulo documenta arriba qué monstruo ataca y por qué.
7. **Sin datos personales**: ni nombre real, ni email, ni rutas locales en el código.
8. **Comentarios y nombres en español**, como el resto del repositorio.

## Pruebas en local

- Permitido: `cc -fsyntax-only` y compilar/ejecutar las pruebas propias del módulo si
  tardan menos de 5 segundos y no abren los PDF de `out/`.
- Prohibido: generar PDFs, ejecutar la arena, medir, compilar MuPDF. Eso va en GitHub
  Actions.

## Entrega

Al terminar, cada agente responde con:
- ficheros creados,
- qué funciona y qué no,
- comandos exactos que ejecutó y su resultado.
