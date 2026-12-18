# Banco de tiempos

`banco.sh` mide cuánto tarda cada prueba unitaria de Anacleto y compara la ronda
con la anterior. Es para el **runner de CI**, nunca para la máquina del usuario:
compila todos los módulos y ejecuta cada binario varias veces.

No mide el dibujo de los monstruos (eso es la arena, `medir/arena.py`, y el
arnés de dibujo, `medir/test_anacleto.py`): mide los binarios de
`pruebas/test_*.c`, es decir, los módulos por separado.

## Qué mide

1. Compila `src/*.c` y enlaza cada `pruebas/test_*.c` con `-O3` y
   `-DANACLETO_PRUEBAS`, repitiendo el bucle de `ejecutar.sh` (que no expone
   funciones) pero sin `-g`: aquí importan los tiempos, no depurar.
2. Ejecuta cada binario `N` veces (5 por defecto) desde un directorio de trabajo
   aparte (`construccion/ejecucion`), para que las pruebas no ensucien el
   repositorio.
3. Por prueba calcula **mediana**, **mínimo**, **máximo** y **variación
   relativa**, `(máximo − mínimo) / mediana × 100`. La tabla sale ordenada por
   mediana.
4. Si se le pasa una base (`--base`), compara la mediana de cada prueba con la
   de esa ejecución y **avisa** (sin fallar) si empeora más de un 15 %.

Un binario que no compila, no enlaza o falla al ejecutarse se anota como fallo,
se excluye de la tabla y el banco sigue con los demás. El código de salida es 1
si hubo algún fallo, si no se midió nada o si no hay reloj utilizable, 2 si los
argumentos están mal y 0 si todo fue bien.

## Uso

```sh
# Ronda normal (out/banco/banco.tsv y out/banco/resumen.md)
sh medir/adaptadores/anacleto/pruebas/banco.sh

# Más repeticiones y comparación con la ronda guardada de main
sh medir/adaptadores/anacleto/pruebas/banco.sh \
    --repeticiones 10 --base out/banco/banco.tsv
```

| Opción | Variable | Por defecto | Qué hace |
|---|---|---|---|
| `--repeticiones N` | `REPETICIONES` | `5` | Veces que se ejecuta cada prueba. |
| `--base fichero.tsv` | | ninguna | TSV de otra ronda con el que se compara. |
| `--salida DIR` | `SALIDA` | `out/banco` | Directorio de resultados. |
| | `CC` | `cc` | Compilador (puede traer banderas). |
| | `RELOJ` | `auto` | `auto`, `date` o `time`: reloj usado para medir. |

`--salida DIR` deja:

- `banco.tsv`: tabla reutilizable como `--base`. Columnas: `prueba`,
  `mediana_us`, `minimo_us`, `maximo_us`, `variacion_pct`, `n`.
- `resumen.md`: la tabla en ms, con máquina, compilador, avisos y pruebas no
  medidas.
- `construccion/`: objetos, binarios, las muestras de cada prueba y los
  registros de compilación y enlace (útil cuando algo falla en CI).

## En CI

Se ejecuta en el runner de GitHub Actions, no en local:

```sh
sh medir/adaptadores/anacleto/pruebas/banco.sh --salida out/banco
```

El flujo típico es guardar `banco.tsv` de `main` como base y, en cada PR,
ejecutar el banco con `--base` apuntando a ese fichero; los avisos aparecen en
la salida y en `resumen.md`. Conviene subir `out/banco/` como artefacto para
poder mirar las muestras y los registros de una ronda.

## Por qué los números del runner no son los oficiales

Los resultados oficiales son los de la arena en el Mac del usuario (32 GB,
monstruos reales y límites de 5 minutos), publicados en `docs/` y el `README`.
Los de este banco son otra cosa:

- El runner es una máquina virtual compartida: CPU distinta, vecinos ruidosos,
  frecuencia variable, sin control térmico. Dos rondas iguales pueden diferir
  más de un 15 % sin que el código haya cambiado.
- El reloj es tosco: `/usr/bin/time -p` da centésimas de segundo, así que
  pruebas de pocos milisegundos salen como 0 y su variación no significa nada.
  Donde `date +%s%N` funciona (Linux) se puede forzar `RELOJ=date` para tener
  nanosegundos.
- `-O3` es a propósito más agresivo que el `-O2 -g` de `ejecutar.sh`: el banco
  mide código optimizado, no el binario de depuración.

Sirven para detectar **regresiones relativas** entre dos commits con el mismo
runner, no para afirmar que Anacleto es rápido o lento en absoluto. Antes de
dar por bueno un empeoramiento, mirar la mediana, la variación y las muestras.
