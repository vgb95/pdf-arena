# Quijote

Adaptador de [Quijote](https://github.com/DVerdeV/quijote) (motor en C11 bajo licencia MIT sobre MuPDF 1.28.7) para `pdf-arena`.

Igual que LaminaPDF y `kret-pdf-engine`, este repositorio solo guarda el adaptador (`quijote.c`) y el `CMakeLists.txt` que descarga el motor desde su repositorio público en la versión fijada (`v2.0.0`) y lo enlaza contra las bibliotecas de MuPDF 1.28.7 ya compiladas en `lectores/mupdf/`.

## Compilar y usar

Con las bibliotecas de MuPDF 1.28.7 en `lectores/mupdf/` y CMake en el `PATH` (o en `lectores/cmake/`), desde la raíz del repositorio:

```sh
python3 medir/arena.py compilar
python3 generar.py babel
lectores/bin/quijote out/singularidad_babel.pdf 1000 out/babel 2
```

Para compilar contra una copia local del motor en lugar de descargarlo:

```sh
cmake -S medir/adaptadores/quijote -B lectores/quijote -DCMAKE_BUILD_TYPE=Release \
  -DQUIJOTE_MUPDF_DIR=lectores/mupdf/mupdf-1.28.7-source \
  -DQUIJOTE_FUENTE=/ruta/a/quijote \
  -DCMAKE_RUNTIME_OUTPUT_DIRECTORY=lectores/bin
cmake --build lectores/quijote --parallel
```

Variables de entorno en ejecución:
- `QUIJOTE_TRAZA=1`: imprime por `stderr` qué ruta sigue cada página y cuánto tarda cada fase.
- `QUIJOTE_SIN_JIT=1`: evalúa las funciones tipo 4 en el intérprete, sin código nativo ARM64.
- `QUIJOTE_SOBRE` (`1.5`) y `QUIJOTE_TEXMIN` (`64`): escala y lado mínimo de las texturas en cascada.
- `QUIJOTE_TROZO`: bytes por parte al leer contenido (para las pruebas).

## Pruebas

Con Python 3, NumPy y los nueve PDF en `out/` (`python3 generar.py todos`), `medir/test_quijote.py` ejecuta las 62 pruebas del adaptador (~3 minutos):

```sh
mu=lectores/mupdf/mupdf-1.28.7-source
make -C "$mu" -j6 build=release HAVE_X11=no HAVE_GLUT=no tools
mkdir -p out/clean
for pdf in fractal abismo malla oraculo guiones ovillo; do
    "$mu/build/release/mutool" clean -s "out/singularidad_$pdf.pdf" "out/clean/singularidad_$pdf.pdf"
done
"$mu/build/release/mutool" clean out/singularidad_babel.pdf out/clean/singularidad_babel.pdf
python3 medir/test_quijote.py -v
```
