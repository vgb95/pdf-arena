# Mediciones de Anacleto

> **Nota de la arena:** los dos workflows de GitHub Actions de los que habla este documento
> (`anacleto.yml` y `anacleto-dibujo.yml`) no se incluyeron al fusionar el PR: el repositorio
> no tiene CI. Siguen en el fork del autor. Los resultados oficiales están en la
> [web de la arena](https://devruso-php-caca.github.io/pdf-arena/).

Cómo se mide Anacleto en la arena del repositorio y cómo se repite el ciclo sin la máquina
del autor. Todo lo que sigue sale de `medir/arena.py`, `medir/adaptadores/comun.h`,
`medir/adaptadores/anacleto/`, `medir/test_anacleto.py`, `medir/referencia.py`, `docs/` y
los dos workflows de `.github/workflows/`. Si algo cambia en esos ficheros, este documento
hay que cambiarlo a la vez.

Regla del proyecto: en local, como mucho, `cc -fsyntax-only` y las pruebas propias de un
módulo si tardan menos de 5 s y no abren los PDFs de `out/`. Generar PDFs, medir, compilar
el lector de referencia y pasar la arena se hace en GitHub Actions, nunca en la máquina
del autor.

## 1. Qué mide la arena

### 1.1 Las 12 sesiones

Una **sesión** es un proceso nuevo del lector que abre un PDF una sola vez y dibuja una
página con el lado mayor a **1000 px** (`LADO = 1000`). La arena mide **12 sesiones**:
las 9 portadas (página 1 de cada monstruo) y tres sesiones más que atacan el árbol de
páginas y el zoom.

| # | PDF | Sesión | Página |
|---|---|---|---|
| 1 | fractal | portada | 1 |
| 2 | gigapixel | portada | 1 |
| 3 | abismo | portada | 1 |
| 4 | malla | portada | 1 |
| 5 | infinito | portada | 1 |
| 6 | babel | portada | 1 |
| 7 | oraculo | portada | 1 |
| 8 | guiones | portada | 1 |
| 9 | ovillo | portada | 1 |
| 10 | infinito | aleatoria | 982.335 |
| 11 | infinito | honda | 999.999 |
| 12 | babel | zoom | 2 |

La página 982.335 sale de `random.Random('pdf-arena').randrange(2, 1_000_000)`: es fija, para
que la medición se pueda repetir. La página 999.999 es la más honda del árbol. La página 2 de
babel es la primera ampliada 10^20 veces sobre su centro.

### 1.2 Un proceso por sesión

El adaptador de Anacleto (`anacleto.c`) sigue el protocolo de `medir/adaptadores/comun.h`:

```
lectores/bin/anacleto FICHERO.pdf LADO_PX PREFIJO PAGINA [PAGINA...]
```

Abre el documento una vez, construye el índice del árbol de páginas (si puede) y, por cada
página pedida, mide el tiempo de localizarla y calcular su tamaño. Por la salida estándar
emite una línea JSON por paso, en cuanto el paso termina:

```json
{"paso":"motor","nombre":"Anacleto","version":"0.1.0"}
{"paso":"abrir","s":0.003,"paginas":1000000}
{"paso":"pagina","n":1,"s":3.31,"pt":[612,792],"px":[773,1000]}
```

- `abrir` incluye abrir el PDF y construir el índice del árbol; informa de cuántas páginas
  tiene el documento.
- `pagina` incluye localizar la página, aplicar caja, rotación y `/UserUnit`, y calcular
  los píxeles del lienzo. El PPM (`PREFIJO_pN.ppm`) se escribe **después** del evento: ese
  volcado queda fuera de la medición.
- `s` es tiempo de reloj del paso, no CPU.

El adaptador respeta `SIGTERM` y `SIGINT`: sale con 128+señal (143 o 130) y no deja PPMs a
medias. Un adaptador que no atienda la señal se lleva `SIGTERM` y, 3 s después, `SIGKILL` a
todo su grupo de procesos.

### 1.3 Qué se mide y cómo se corta

Para cada sesión, el orquestador guarda `wait4` sobre el proceso del adaptador:

- `real`: segundos de reloj desde que arranca hasta que termina.
- `cpu`: `ru_utime + ru_stime` (usuario + sistema). Si supera a `real`, el lector usa varios
  núcleos.
- `rss_mb`: `ru_maxrss / 2^20`, el máximo de memoria residente del proceso. En macOS
  `ru_maxrss` viene en bytes.

Los cortes:

- **Tiempo:** `--limite` segundos por sesión (300 por defecto, también en `ronda`). Al
  cumplirse, se manda `SIGTERM` al adaptador; si a los 3 s sigue vivo, `SIGKILL` a su grupo.
  Se conservan los pasos que llegaron a terminar.
- **Memoria:** 24 GB (`MEMORIA_GB = 24`). Cada 250 ms se suma la huella física
  (`ri_phys_footprint`) de todos los procesos del grupo y, si pasa de 24 GB, se mata el
  grupo. El corte por memoria solo funciona en macOS: `huella_grupo()` devuelve 0 en otros
  sistemas.

Cada sesión acaba con un estado: `ok`, `error`, `limite` o `memoria`.

### 1.4 Del adaptador al JSONL

`medir` exige que todos los PDFs salgan de la **misma semilla**: la lee de la cabecera
`%semilla N` que escribe `generar.py`. Si falta o hay varias, se para con un mensaje. Cada
sesión se añade como una línea a `medir/resultados.jsonl` con fecha, máquina, semilla,
lector, PDF, sesión, páginas, lado, límite, estado, código de salida, señal, `real`, `cpu`,
`rss_mb`, motor, pasos y las últimas líneas de `stderr` (con las rutas locales limpiadas).

Las imágenes y los logs van a `out/medidas/` (`{lector}_{pdf}_pN.ppm` y
`{lector}_{pdf}_{sesión}.log`). Si una página sale de un solo color, la arena la marca
`uniforme` y, en la tabla, es un N/A («Página en blanco»): terminar sin error no es dibujar
bien.

### 1.5 Lo que la arena no mide

- No mide la interfaz, el desplazamiento ni el zoom de un visor real: mide el adaptador.
- No mide el tiempo de escritura del PPM.
- No mezcla resultados de semillas distintas: la web usa solo la última semilla de cada
  lector.
- No decide si un dibujo es correcto: las páginas de un color se detectan solas y el resto
  se revisa a ojo (`medir/hoja.png`) o se anota en `medir/veredictos.json`.

## 2. Compilar y medir en GitHub Actions

### 2.1 Regla: la CI, no la máquina del autor

La CI de este repositorio sirve para comprobar que Anacleto **compila, pasa sus pruebas y
dibuja como la referencia**. No mide rendimiento: de GitHub Actions no sale ningún tiempo
de la arena. Los números de rendimiento solo salen de una ronda en una máquina preparada.

### 2.2 Workflow de pruebas (`anacleto.yml`)

Se dispara con `push` y `pull_request` que toquen `medir/adaptadores/anacleto/**` o el
propio workflow. Permisos: solo lectura del contenido.

Tres jobs:

1. **`pruebas`** (matriz `ubuntu-latest` y `macos-latest`):
   - `sh medir/adaptadores/anacleto/pruebas/ejecutar.sh`, con la salida en `registros/pruebas.txt`.
     El script compila cada `src/*.c`, enlaza cada `pruebas/test_*.c` con todos los objetos
     (o solo con su módulo si el enlace completo falla) y ejecuta las pruebas.
   - Solo en macOS: cada fuente pasa además por
     `cc -std=c11 -Wall -Wextra -Werror -fsyntax-only -I .../include -I .../src`.
   - Si algo falla, sube `registros/` como artefacto (7 días).
2. **`saneado`** (`ubuntu-latest`, ASan y UBSan sobre toda la batería): un envoltorio de
   `cc` añade `-fsanitize=address,undefined -fno-sanitize-recover=all -g` a compilación y
   enlace, y `ejecutar.sh` se ejecuta con `CC` apuntando a ese envoltorio. Opciones:
   `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1`, `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`.
3. **`tsan`** (`ubuntu-latest`, solo concurrencia): compila `test_hilos` con `src/hilos.c` y
   `test_perfil` con `src/perfil.c` usando `-fsanitize=thread` y los ejecuta con
   `TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1`. Antes ajusta
   `vm.mmap_rnd_bits=28` si el sistema lo permite.

Los dos jobs de sanitizadores tienen su propio tiempo límite: no son la vía para medir
rendimiento, porque los sanitizadores lo cambian todo.

### 2.3 Workflow de dibujo (`anacleto-dibujo.yml`)

Se dispara a mano (`workflow_dispatch`, por ejemplo
`gh workflow run anacleto-dibujo.yml`) o con `push`/`pull_request` que toquen
`generar.py`, `medir/test_anacleto.py`, `medir/adaptadores/comun.h`, el adaptador de
referencia, `medir/adaptadores/anacleto/**` o el workflow. Corre en `macos-latest`, con
`timeout-minutes: 120`, `CC=clang`, Python 3.12 y `numpy` instalado con `pip`.

Los pasos son:

1. Compilar el lector de referencia y su binario de `lectores/bin` (`dibujo.sh`).
2. Compilar `lectores/bin/anacleto` con todos los módulos de `src/` (`dibujo.sh anacleto`).
3. Generar variantes pequeñas de cada monstruo con `generar.py` y comparar los PPM de
   Anacleto con los de la referencia (`dibujo.sh probar`, que ejecuta
   `python3 medir/test_anacleto.py --generar`).
4. Subir `out/` como artefacto **siempre** (14 días): ahí quedan las variantes `.peq.pdf`,
   `out/resumen.txt` y, si algo falla, PPMs de la página 1 en `out/ppm/`.

El arnés compara la diferencia media por canal con una tolerancia por monstruo
(4 a 25 según el caso, `--tolerancia` en `test_anacleto.py`), detecta páginas en blanco y
falla si el tamaño no coincide. Para un detalle por píxeles está
`pruebas/comparar_ppm.py REFERENCIA.ppm COMPARADO.ppm` (diferencia media y por canal,
porcentaje de píxeles distintos, mapa de diferencias opcional).

Ojo al leer un check verde: los pasos de compilar Anacleto y de comparar llevan hoy
`continue-on-error: true` con un TODO (falta conectar el dispositivo de dibujo). Un job
verde no significa todavía que el dibujo coincida: hay que mirar el resultado de cada paso
y el `out/resumen.txt` del artefacto. Además, si faltan los binarios, el arnés avisa y sale
con 0: un verde puede significar que no se comparó nada.

### 2.4 La ronda completa en un runner

No hay ningún workflow que ejecute la ronda: los dos workflows de arriba son de pruebas y
de dibujo. La ronda se lanza a mano en una máquina preparada:

```sh
python3 medir/arena.py compilar   # compila los adaptadores que haya en lectores/
python3 medir/arena.py ronda      # equivale a: generar.py todos -> medir todo -> referencia -> hoja -> web -> tabla
```

`ronda` (con `--limite` opcional) hace, en orden:

1. `python3 generar.py todos`: PDFs nuevos con una semilla al azar (unos 3 GB en `out/`, unos
   minutos).
2. `medir` con todos los lectores de `LECTORES` (los que no estén compilados se saltan),
   todos los PDFs y las 12 sesiones, con el límite de 300 s.
3. `python3 medir/referencia.py`: respuestas correctas de babel, oraculo, guiones y ovillo.
4. `arena.py hoja`, `arena.py web` y `arena.py tabla`: hoja de miniaturas, web de `docs/` y
   resumen del `README.md`.

**Coste:** la estimación del propio `arena.py` es de unas 4 h. El peor caso teórico es
nº de lectores × 12 sesiones × 300 s, más la generación de PDFs y la web, así que puede
variar mucho. Necesita `numpy` y `Pillow`, `lectores/` con todos los binarios compilados y
sitio para los PDFs, las imágenes y los logs.

**En un runner de GitHub:** solo tiene sentido en un runner autoalojado con `lectores/`,
los binarios compilados y el mismo hardware de referencia; en un runner alojado por GitHub
faltan los lectores y los números no serían comparables. Si hace falta lanzarla desde
Actions, se añade un job con `workflow_dispatch` en ese runner que ejecute
`python3 medir/arena.py ronda`; hoy no hay ninguno. Además `ronda` actualiza
`medir/resultados.jsonl`, `docs/` y el `README.md`, que son oficiales: la ronda oficial la
hace el mantenedor, no un PR. Para una comprobación rápida de Anacleto en un runner basta
con:

```sh
python3 generar.py todos --semilla N
python3 medir/arena.py medir --lectores anacleto --sesiones portada
```

Eso añade líneas a `medir/resultados.jsonl`: aparta el fichero antes y restáuralo después, y
no lo incluyas en la PR.

## 3. Comparar con los resultados de los demás lectores

### 3.1 `medir/resultados.jsonl`

Es un fichero versionado, con una línea por sesión. La función `ultimos()` de `arena.py` se
queda con el último resultado de cada (lector, PDF, sesión), y **solo con la última semilla
de cada lector**: los resultados de rondas distintas no se mezclan. Las líneas antiguas sin
semilla se ignoran.

Para comparar a Anacleto con el resto:

- no se toca `medir/resultados.jsonl`;
- se lee la última semilla de cada lector y se comparan las mismas sesiones;
- si hace falta una comparación fina, se copia el JSONL a un directorio de trabajo y se
  filtra allí.

### 3.2 La web de `docs/`

`python3 medir/arena.py web` regenera `docs/datos.js` (el objeto `window.ARENA`) y las
miniaturas `docs/img/*.webp` a partir de `medir/resultados.jsonl`, las imágenes de
`out/medidas/` y las referencias. La página (`index.html`, `visor.css`, `visor.js`) está
escrita a mano y no se regenera. `arena.py tabla` reescribe el resumen del `README.md`
entre `<!-- arena:inicio -->` y `<!-- arena:fin -->`.

Nada de eso se edita a mano ni se manda en una PR: `datos.js`, las imágenes y el resumen del
README son derivados de los resultados oficiales. Para comprobar la web sin servidor basta
abrir `docs/index.html`.

### 3.3 Qué hace una PR y qué hace el mantenedor

- Un PR trae **código**: módulos, pruebas, adaptador, este documento.
- Los números van en la descripción del PR, con máquina, fecha, semilla(s) y comandos.
- El mantenedor hace la ronda oficial con semilla nueva, mide a todos los lectores en la
  misma máquina y publica la web y el README.
- Adaptar el lector a una semilla concreta, o a la forma en que escribe `generar.py`, es
  hacer trampas y un PR así no entra.

## 4. Cómo se lee una tabla de resultados

### 4.1 Columnas

- **Lector** y **Bien**: cuántas sesiones acaban en `ok` (terminan y no salen en blanco).
- **Dibujar** (métrica por defecto, el paso `pagina`): del documento abierto a la página
  dibujada.
- **Abrir**: hasta que el lector sabe cuántas páginas tiene el documento.
- **CPU**: usuario + sistema de todo el proceso. Si es mayor que el tiempo real, usa varios
  núcleos.
- **Memoria**: RSS máximo del proceso, en escala logarítmica de 10 MB a 24 GB.
- **Diferencia**: solo en las pruebas con respuesta correcta calculable (babel páginas 1 y
  2, oraculo, guiones y ovillo); diferencia media por canal con la referencia, de 0 a 255.

Cada celda se puede ordenar; la mejor de cada columna se resalta (en tiempo, CPU y memoria,
solo entre las que dibujan bien y no se cortaron).

### 4.2 Estados

- **ok**: el paso terminó y la página no es uniforme. Se muestra el tiempo.
- **límite**: no terminó en el tiempo dado. Se muestra `> 5 min` (o `> N s` si el límite no
  es múltiplo de 60). Puede conservar pasos anteriores terminados.
- **N/A**: falló o dibujó mal. Se muestra `N/A` con el motivo (error del adaptador, señal,
  «Página en blanco», o un veredicto anotado a mano) y, entre paréntesis, el tiempo si el
  paso llegó a terminar.
- Sin dato: la sesión no se ha medido para ese lector.

Un N/A **no es lo mismo** que un corte: el corte dice «no le dio tiempo»; el N/A dice «falló
o el dibujo no vale». Y un tiempo verde no es un buen dibujo: hay que mirar la miniatura.

### 4.3 Diferencia con la referencia

Más baja es mejor, pero no es un veredicto por sí sola:

- 0 es dibujo idéntico;
- una diferencia pequeña puede ser invisible (antialiasing distinto);
- una diferencia grande puede ser una política legítima (por ejemplo, pintar todo píxel
  que toca una figura) si la imagen se parece a la referencia;
- si no hay referencia para esa prueba, no hay columna.

La referencia se calcula con `medir/referencia.py` (numpy, sin ningún lector) a partir de
las constantes de `generar.py`; si cambian los parámetros por defecto de un monstruo, hay
que cambiarlos también allí. La última palabra la tiene la miniatura, no el número.

### 4.4 RSS frente a huella

- **RSS** (`rss_mb`) es el máximo de memoria residente del proceso principal que devuelve
  `wait4`. Es lo que se enseña en la columna «Memoria».
- **Huella** (`ri_phys_footprint`) es lo que se usa para el corte de 24 GB: suma todos los
  procesos del grupo y cuenta la memoria comprimida y la paginada a disco.

Por eso un lector puede aparecer con un RSS muy por debajo de 24 GB y aun así haber sido
cortado por memoria, y un adaptador que lanza procesos hijos puede tener un RSS pequeño y
una huella grande. Cuando una sesión se corta, la tabla pone `≥` delante de CPU y memoria:
son cotas inferiores.

### 4.5 Trampas al leer

- Comparar números de máquinas o rondas distintas: no son comparables.
- Confundir «termina» con «dibuja bien».
- Mirar solo el total y no la sesión que falla.
- Comparar el RSS de un lector con procesos hijos con el de uno de un solo proceso.
- Dar por bueno un tiempo de una sola ejecución: el ruido del runner puede ser mayor que
  la diferencia.

## 5. Reglas de honestidad

### 5.1 Sin atajos

Prohibido mirar nombres de fichero, semillas o constantes de `generar.py` para saltarse
trabajo. Las optimizaciones deben valer para cualquier PDF: subpíxel, celdas menores que el
píxel, bloques repetidos, área cubierta. Un atajo así se nota en cuanto la ronda cambia de
semilla, y es motivo de rechazo.

### 5.2 Varias semillas

Una sola ejecución no demuestra nada. Antes de cantar un récord:

- al menos tres semillas distintas (una al azar por ronda; nunca una elegida después de ver
  el resultado);
- todas las sesiones de las que se presume, no solo la que sale bien;
- los mismos comandos y el mismo límite en todas;
- `generar.py todos --semilla N` para repetir una semilla concreta, y `--semilla` solo para
  depurar.

La web oficial usa una semilla por lector y ronda; eso no convierte una única ejecución en
prueba de nada.

### 5.3 Margen

El runner no es un banco de precisión: carga compartida, frecuencia variable y cachés hacen
que la misma prueba oscile. Regla práctica:

- repite la misma sesión, semilla y máquina al menos 3 veces;
- solo llama mejor a un resultado si el peor de los nuevos es mejor que el mejor de los
  antiguos (rangos sin solape);
- si los rangos se solapan, es «igual dentro del ruido», y se dice así;
- no compares entre máquinas ni entre rondas.

### 5.4 Qué se publica

- Se publican todos los resultados, los buenos y los malos; un N/A se explica con su motivo.
- No se retiran sesiones ni se sube la tolerancia del arnés para que pase algo.
- No se añade un veredicto para tapar un dibujo incorrecto: `medir/veredictos.json` es para
  dibujos erróneos vistos a ojo o para dar contexto a un N/A, y lo mantiene el mantenedor.
- Nada de datos personales ni rutas locales en ficheros versionados.
- Nada de otros lectores en código, comentarios ni documentación.

## 6. Lista de comprobación antes de una PR con números nuevos

- [ ] Compila sin avisos: `cc -std=c11 -Wall -Wextra -Werror -fsyntax-only` en cada `src/*.c`
      (lo hace el job de macOS).
- [ ] `ejecutar.sh` en verde en CI, en Linux y macOS.
- [ ] ASan/UBSan en verde sobre toda la batería.
- [ ] TSan en verde en las pruebas de concurrencia (`hilos`, `perfil`).
- [ ] Workflow de dibujo revisado: artefacto `out/`, `out/resumen.txt` y PPMs; sin páginas en
      blanco ni N/A inesperados.
- [ ] Tolerancias del arnés intactas (o cambio justificado y acordado antes).
- [ ] Números de al menos 3 semillas, repetidos 3 veces por sesión, con rangos sin solape
      antes de afirmar una mejora.
- [ ] Comandos exactos, máquina, fecha, commit, semilla(s) y límite en la descripción.
- [ ] Tabla con sesión, estado, tiempo de dibujar, tiempo de abrir, RSS, CPU y diferencia.
- [ ] `medir/resultados.jsonl`, `medir/veredictos.json`, `docs/`, el resumen del `README.md`,
      `generar.py` y `medir/arena.py` sin cambios.
- [ ] Sin rutas locales ni datos personales.
- [ ] Sin menciones a otros lectores ni a sus autores.
- [ ] Sin prometer que la web o el README cambiarán: la ronda oficial es del mantenedor.

## Índice

1. Qué mide la arena
   - Las 12 sesiones
   - Un proceso por sesión
   - Qué se mide y cómo se corta
   - Del adaptador al JSONL
   - Lo que la arena no mide
2. Compilar y medir en GitHub Actions
   - Regla: la CI, no la máquina del autor
   - Workflow de pruebas (`anacleto.yml`)
   - Workflow de dibujo (`anacleto-dibujo.yml`)
   - La ronda completa en un runner
3. Comparar con los resultados de los demás lectores
   - `medir/resultados.jsonl`
   - La web de `docs/`
   - Qué hace una PR y qué hace el mantenedor
4. Cómo se lee una tabla de resultados
   - Columnas
   - Estados
   - Diferencia con la referencia
   - RSS frente a huella
   - Trampas al leer
5. Reglas de honestidad
   - Sin atajos
   - Varias semillas
   - Margen
   - Qué se publica
6. Lista de comprobación antes de una PR con números nuevos
7. Qué no he podido comprobar

## Qué no he podido comprobar

- No he ejecutado nada: ni compilador, ni pruebas, ni la arena, ni una ronda, ni git. Solo he
  leído ficheros y escrito este documento.
- No tengo ningún número de Anacleto: no hay líneas suyas en `medir/resultados.jsonl` ni en
  `docs/datos.js`, así que no puedo afirmar tiempos, memoria ni que sus dibujos coincidan.
- No he podido ver el estado de los workflows en GitHub ni si el runner de macOS tiene lo
  necesario; eso se comprueba en Actions.
- El coste de ~4 h de `ronda` es la estimación del docstring de `arena.py`, no una medición
  mía.
- `medir/arena.py` estaba cambiando mientras leía: Anacleto ya está en `LECTORES`,
  `comando()` y `compilar()`, pero los detalles pueden cambiar otra vez. Este documento
  refleja lo que leí en esta sesión.
- Que el corte por memoria no funcione fuera de macOS lo deduzco del código
  (`huella_grupo()` devuelve 0), no de haberlo probado en un runner Linux.
