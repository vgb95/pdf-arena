# PDF arena

Vamos a dejar dos cosas claras. Aquí se viene llorado de casa. Y estamos aquí para medirnos los lectores.
Cualquier otro drama que tengas, ego herido y demás pataletas del kindergarten te los llevas a tuiter, que ahí, si
quieres, nos embadurnamos los dos en aceite, nos tiramos al barro y ganamos views y elonbucks.

## No se lo que es, pero ¿donde puedo verlo?

Aquí: [https://devruso-php-caca.github.io/pdf-arena/](https://devruso-php-caca.github.io/pdf-arena/)

## Lo he visto, pero ¿qué es esto?

Esto es el arena bench que vamos a usar para comparar los mejores lectores de PDF del mundo. Se aceptan PRs para añadir
contrincantes. Si mandas uno, tu código entra bajo la [licencia MIT](LICENSE) del repo.

El bench es un `generar.py` que escupe unos cuantos PDFs (ver más abajo para detalles). Tu lector los tiene que poder
abrir, hacer zoom y saltar por las páginas. Medimos:

* tiempo que tarda en abrir
* tiempo que tarda en saltar a una página aleatoria
* CPU y RAM que usa

Y ya está. Así de simple.

Los PDFs no están en el repositorio (algunos pesan varios GB): se generan en local con `generar.py`.

## Uso

Requisitos: Python 3 y numpy.

```sh
python3 generar.py todos            # genera los nueve en ./out
python3 generar.py fractal          # o uno concreto
python3 generar.py --help           # todos los parámetros
```

Ocupan unos 3 GB en total.

Cada vez que ejecutas `generar.py`, los PDFs salen escritos de otra forma: otros nombres, otro orden, otros operadores
equivalentes, los mismos números con otras cifras. El dibujo no cambia. ¿Por qué? Para que nadie venga a hacerse el listo
con un lector que reconoce los ficheros en vez de leerlos.

Las pruebas las ejecuto yo, cada ronda con una semilla al azar que no se publica hasta que están los resultados. Con
`--semilla N` repites unos PDFs concretos, y eso sirve para depurar, nada más. Adaptar el código a una semilla concreta
(o a la forma en que escribe `generar.py`) es hacer trampas, y un PR así no entra. Tu lector tiene que dibujar bien los
PDFs salgan con la semilla que salgan.

Para añadir [El Puntillista](medir/adaptadores/puntillista/README.md) a la arena basta con compilarlo junto a MuPDF.

## Los monstruos

| Fichero | Peso | Qué ataca |
|---|---|---|
| `singularidad_fractal.pdf` | 23 KB | 11 niveles de Form XObjects anidados: 48,8 millones de rosetas, 29.000 millones de curvas Bézier y 12 millones de grupos de transparencia, con modos de fusión, máscaras suaves y un sombreado con función PostScript que se evalúa por píxel. |
| `singularidad_gigapixel.pdf` | 2,5 GB | Una imagen RGB de 46.341 × 46.341 px: más de 2^31 píxeles (desborda contadores de 32 bits), 6 GB sin comprimir. |
| `singularidad_abismo.pdf` | 100 MB | Una página de 381 km × 381 km (`/UserUnit 75000`, el máximo de la especificación). Plano urbano en quadtree con detalle a todos los niveles de zoom: 1,4 millones de manzanas en un único path, 1 millón de edificios y 1,4 millones de rótulos. Una cadena de zoom baja hasta celdas de ~0,1 mm, donde la precisión float32 deja de servir. |
| `singularidad_malla.pdf` | 106 MB | 36 millones de triángulos en dos sombreados de malla de Gouraud plegados sobre sí mismos; uno sirve además de máscara de luminancia del otro. |
| `singularidad_infinito.pdf` | 330 MB | 1.000.000 de páginas en un laberinto: árbol de páginas de 1.000.000 de niveles de profundidad, diccionarios comprimidos en object streams repartidos al azar, `/MediaBox`, `/Rotate` y `/Resources` heredados de nodos lejanos, un fractal distinto en cada página, tamaños de 30 × 30 pt a 381 km y 1.000.000 de marcadores. |
| `singularidad_babel.pdf` | 53 KB | Patrones de mosaico dentro de patrones de mosaico, 42 niveles: 10^84 celdas, más que átomos hay en el universo observable. Las últimas son más pequeñas que la longitud de Planck. Cada nivel usa dos patrones del siguiente, así que dibujar una sola celda de cada uno tampoco te salva: son 2^42 caminos. La página 2 es la primera ampliada 10^20 veces. |
| `singularidad_oraculo.pdf` | 15 KB | Un conjunto de Mandelbrot que calcula el propio PDF: una función PostScript sin bucles, con 10.000 iteraciones desenrolladas (más de 410.000 operadores), que se evalúa en cada píxel y otra vez con cada zoom. |
| `singularidad_firmamento.pdf` | 20 KB | El oráculo encuadrado en su cardioide, con una retícula de trampas diminutas que solo se activan pasadas 400 iteraciones: dentro del negro aparece un cielo de estrellas de uno o dos píxeles. Quien rellene un bloque porque todo su borde llega al tope de iteraciones, en vez de calcular cada píxel, se queda sin estrellas. |
| `singularidad_enigma.pdf` | 300 KB | Cada píxel cifra sus coordenadas con 100.000 rondas de una red de Feistel, con una clave distinta en cada ronda: (x, y) → (y, (x + y² + k) mod 4093). Solo enteros por debajo de 2^24: la respuesta es exacta incluso en float32. No hay ciclos que detectar, ni bloques repetidos que enrollar, ni parecido entre vecinos que interpolar. Hay que calcularlo todo. |
| `singularidad_guiones.pdf` | 23 KB | 999 líneas discontinuas con guiones de una millonésima de punto: 10^13 guiones. La proporción de guion y hueco cambia de una línea a otra y forma un dibujo; quien pinte la línea continua lo pierde. |
| `singularidad_ovillo.pdf` | 8 MB | Un único path relleno con 1.000.002 aristas que cruzan la página de lado a lado y se cortan entre sí: 333.334 agujas mucho más finas que un píxel. |
| `singularidad_cebolla.pdf` | 13 MB | 100.000 recortes circulares seguidos, sin `q` ni `Q` entre ellos: el recorte es la intersección de todos los anteriores. Después de cada uno se pinta la página entera de otro color, que solo cae en lo que queda. Quien guarde una máscara por recorte necesita terabytes; quien vuelva a intersecarlos todos en cada relleno, 10^10 pruebas. |

`babel`, `oraculo`, `firmamento`, `enigma`, `guiones`, `ovillo` y `cebolla` castigan la fuerza bruta, pero un lector listo puede con ellos: su respuesta correcta se calcula en `medir/referencia.py`, con numpy y sin ningún lector de PDF, en unos minutos los siete. No hay excusas.

## Mediciones de referencia

<!-- arena:inicio -->
**Los resultados, prueba a prueba y con filtro de lectores, están en [la web de la arena](https://devruso-php-caca.github.io/pdf-arena/).**

Última ronda: 23 lectores en un Apple M1 Pro, 32 GB, con la semilla `836952754`. Cada prueba arranca el lector en un proceso nuevo, abre el PDF y dibuja una página con el lado mayor a 1000 px; se corta a los 5 min o si pasa de 24 GB de memoria.

Terminar sin error no es dibujar bien. Cada miniatura es lo que devolvió el lector: las marcadas en rojo son los N/A, y donde no hay imagen se indica por qué. La primera fila es la respuesta correcta de los PDFs en los que se puede calcular sin ningún lector (`medir/referencia.py`).

![Miniaturas de cada lector en cada prueba](medir/hoja.png)

**Para repetir las mediciones:**

1. `python3 generar.py todos --semilla 836952754` escribe los PDFs de esta ronda.
2. `python3 medir/arena.py compilar` compila los adaptadores.
3. `python3 medir/arena.py medir` mide (`--help` para elegir lectores y PDFs) y guarda los resultados en `medir/resultados.jsonl`.

`python3 medir/arena.py ronda` hace una ronda completa con una semilla nueva. `python3 medir/arena.py web` regenera los datos de la web (en `docs/`) y `python3 medir/arena.py tabla`, el resumen del README.

**Cómo se mide cada lector.** Cada uno tiene un adaptador en `medir/adaptadores/` que usa su librería directamente. Los lectores se buscan en `lectores/`, fuera de git.

- **PDFium y Xpdf**: binarios oficiales ([PDFium](https://github.com/bblanchon/pdfium-binaries), [Xpdf](https://www.xpdfreader.com/download.html)). Xpdf no tiene librería: cada paso es un proceso nuevo (`pdfinfo` para abrir y `pdftoppm` para cada página), que vuelve a abrir el documento.
- **MuPDF y Ghostscript**: compilados desde su código fuente. Ghostscript dibuja con suavizado (`-dGraphicsAlphaBits=4`), como en los visores.
- **SumatraPDF**: solo existe para Windows. Se mide su motor, la copia modificada de MuPDF de su repositorio, compilada en macOS y con los mismos pasos que da la aplicación al abrir (medidas de todas las páginas e índice) y al dibujar (extraer antes el texto y los enlaces). No incluye su ventana, su caché ni las fuentes de Windows.
- **Sioyek**: su versión publicada (2.0.0) usa MuPDF 1.20.0. Se mide con los pasos que da la aplicación al abrir (la página central, el índice) y, a la vez que dibuja, con sus hilos de fondo, que reabren el documento para medir todas las páginas y extraer todo el texto, y calculan el MD5 del fichero.
- **[El Puntillista](medir/adaptadores/puntillista/README.md)**: no es un visor de uso general. Reconoce las construcciones concretas de estos PDFs, tal como los escribía `generar.py` antes de la semilla, y las dibuja con algoritmos propios; el resto se lo deja a MuPDF. Con los PDFs de semilla no reconoce ninguna y todo lo dibuja MuPDF.
- **[LaminaPDF](https://github.com/SecureCMD/laminapdf)**, **[kret-pdf-engine](https://github.com/no0bie/kret-pdf-engine)** y **[BoquitaPDF](https://github.com/AlekJulM/BoquitaPDF)**: motores propios (kret-pdf-engine y BoquitaPDF en C11 desde cero, sin MuPDF ni PDFium) que CMake descarga y compila desde su repositorio, en la versión fijada en su adaptador. Todos dibujan con todos los núcleos.
- **[Quijote](https://github.com/DVerdeV/quijote)**: motor propio sobre MuPDF 1.28.7, que CMake descarga y compila desde su repositorio, en la versión fijada en su adaptador. Dibuja con motores propios lo que a un rasterizador corriente le cuesta minutos (geometría más fina que un píxel, patrones anidados, funciones larguísimas, imágenes y mallas enormes) y deja el resto a MuPDF. Reparte el trabajo entre todos los núcleos.
- **[Churro](medir/adaptadores/churro/README.md)**: PHP puro, sin librerías de dibujo (solo el zlib de PHP), con analizador, rasterizador e intérprete propios. Se mide con PHP 8.6.0 compilado desde su código fuente, con el JIT activado, y reparte los sombreados caros entre los núcleos con procesos (`pcntl_fork`).
- **[Anacleto](medir/adaptadores/anacleto/README.md)**: motor propio en C11 desde cero, sin MuPDF, sin PDFium y sin dependencias externas: analizador, intérprete, descompresor Inflate paralelo, rasterizador, sombreados, transparencia y pool de hilos propios; se compila con `cc -std=c11 -O3 -pthread` desde su código fuente.
- **[vibe-pdf](medir/adaptadores/vibepdf/README.md)**: MuPDF, pero divide cada página en 62.500 baldosas de 4 × 4 píxeles y abre un proceso nuevo por baldosa, que reabre el documento, dibuja la página entera y conserva su trozo. No se mide: con el límite de 5 minutos no terminaría ninguna página (la más rápida, la de los guiones, le llevaría unos 47).
- **[PDFinitivo](https://github.com/WinixRunFun/PDFinitivo)**: motor propio en Rust, sin MuPDF ni PDFium, que Cargo descarga y compila desde su repositorio, en la versión fijada en `medir/arena.py`. Dibuja con todos los núcleos.
- **[Darkline](https://github.com/anomalyco/darkline)**: lector en Rust de Anomaly, de código abierto (MIT o Apache-2.0). Se mide su motor, el crate `reader-core` (hayro, de Linebender, con sus parches, dibujando en CPU con vello_cpu), compilado desde su repositorio en el commit fijado en `medir/arena.py` y con el adaptador como ejemplo del crate. Dibuja cada página entera como su orden `darkline render`, con los hilos del rasterizador (8 como mucho). Su motor deja de dibujar una página cuando pasa de su presupuesto de seguridad.
- **[ONLYOFFICE](https://github.com/ONLYOFFICE/core)**: su motor de PDF (`PdfFile`, que lee el PDF con un Xpdf modificado y dibuja con su propio rasterizador, sobre AGG), el de las aplicaciones de escritorio y, compilado a WebAssembly, el del visor de ONLYOFFICE Docs. Se usan las librerías oficiales de ONLYOFFICE Desktop Editors 10.0.0 para Mac, con las cabeceras de su repositorio en la misma compilación. Dibuja cada página entera como su visor (`ConvertToPixels`); las fuentes del sistema se cargan antes de abrir el documento.
- **[Galgo](https://github.com/s-counago/galgo)**: motor propio en Rust, sin MuPDF ni PDFium y sin dependencias, que Cargo descarga y compila desde su repositorio, en la versión fijada en `medir/arena.py`. Descomprime cada flujo Deflate con todos los núcleos a la vez y dibuja por área cubierta, también con todos los núcleos.
- **[Centollo PDF](https://github.com/kudedev/centollo-pdf)** es un lector en Rust (MIT) con versiones modificadas de Hayro y Vello CPU (MIT o Apache-2.0) y scan-inflate (Apache-2.0). Dibuja en CPU con hasta 24 hilos y descomprime las imágenes Flate grandes por franjas. Cargo compila su adaptador `centollo-arena` desde el commit fijado en `medir/arena.py`.
- **[Tinta](https://github.com/ivanheral/tinta)**: visor minimalista en Rust + egui sobre MuPDF, un solo ejecutable estático. Cargo lo descarga y compila desde su repositorio, en la versión fijada en `medir/arena.py`; su binario trae el modo arena integrado (`tinta --arena`), sin adaptador aparte.
- **ASSCII** (de [@LarryWalters_](https://x.com/LarryWalters_)): lector de broma en C, sobre MuPDF 1.28.7, en `medir/adaptadores/asscii/`. MuPDF interpreta la página y un dispositivo propio la convierte en 80 × 40 caracteres ASCII con dos colores ANSI 256 cada uno; nunca la rasteriza. Para la arena, cada carácter se dibuja con su glifo de 8 × 8 y se amplía a 1000 px, así que todas sus pruebas salen N/A: es arte ASCII, no una imagen de la página.
<!-- arena:fin -->
