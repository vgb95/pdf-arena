# ASSCII PDF Engine 0.9 · ANSI 256

**Autor del motor ASSCII** · `@LarryWalters_`

> Pixels are an unnecessary abstraction.
>
> Everything is a character if you lower your expectations enough.

Renderizador experimental en C11. MuPDF 1.28.7 interpreta el PDF. ASSCII decide qué signo de puntuación merece cada región del documento. El presupuesto ordinario de una página cuadrada es de 3200 caracteres.

## Paletas de terminal

> We had 16 million colors. We kept the ones with escape codes.

ANSI 256 es la opción predeterminada en el visor y en PDF Arena. Tras compilar el lector, genera la prueba Guiones y ábrela desde la raíz de PDF Arena.

```sh
python3 generar.py guiones
lectores/bin/asscii out/singularidad_guiones.pdf --interactive --layout
```

Para otro documento sustituye la ruta por la del PDF que quieras abrir.

| Opción | Salida de terminal | Colores de la exportación PPM |
|---|---|---|
| `--palette ansi256` | `ESC[38;5;N;48;5;Mm` | Cubo RGB y grises de xterm |
| `--palette ansi16` | SGR 30–37, 90–97, 40–47 y 100–107 | Referencia VGA de 16 colores |
| `--palette truecolor` | SGR 38;2 y 48;2 | RGB de 24 bits, como en 0.8 |
| `--palette mono` o `--mono` | Sin secuencias de color | Negro sobre blanco |

En el visor, pulsa `a` e Intro para pasar de ANSI 256 a ANSI 16, TrueColor y de nuevo ANSI 256. Con `c` e Intro se desactiva y recupera el color. Cuando se inicia en monocromo, `c` activa ANSI 256. Los párrafos reorganizados usan los tonos de la terminal. Usa `--layout` para ver la misma cuadrícula que en Arena.

En ANSI 256 se reservan los índices 0–15 para el tema de la terminal. Los índices 16–231 representan el cubo de 6 × 6 × 6 y los 232–255, la rampa gris. Se elige el color más próximo en RGB. Si las dos tintas de un carácter visible coinciden al reducirlas, se busca un primer plano distinto. Las terminales con paleta personalizada pueden diferir del PPM, especialmente en ANSI 16. Cada línea con color termina en `ESC[0m`.

## Dos colores por celda

> We discovered colors. Apparently there are millions of them.

Desde la versión 0.8 cada celda tiene un carácter ASCII imprimible, un color de primer plano y otro de fondo.

- `--color` fuerza los escapes de la paleta elegida incluso si stdout es una tubería. Las redirecciones ordinarias y `--output` generan texto plano sin escapes. La opción `--reflow` siempre da texto plano.
- `--mono` deja la terminal en sus colores normales y el PPM en negro sobre blanco. Los glifos se eligen con la luminosidad del resultado RGB actual. Algunos pueden diferir de 0.7.
- El adaptador de Arena y el PPM local usan por defecto los mismos índices y valores RGB de ANSI 256. El lado en píxeles solo interviene al ampliar los glifos. El protocolo JSON nunca incluye secuencias ANSI.

El color de texto y trazos se compone sobre el color anterior. Para tonos continuos, ASSCII calcula la fracción de tinta de cada glifo de 8 × 8 y reparte el color entre las dos tintas de la celda. Mantiene una diferencia visible incluso cerca del negro, lo que aclara algunas sombras. Los glifos de una terminal pueden tener otra cobertura. La cuadrícula en STANDARD sigue limitada a 3200 caracteres y hasta dos colores por carácter. No se guarda una imagen de la página debajo.

## Arranque rápido en Windows con Docker

Desde PowerShell en la raíz del repositorio, con Docker Desktop en modo Linux y el binario Linux ya compilado, genera el PDF de ejemplo. Si usas un contenedor de desarrollo, sustituye `asscii-lab` por su nombre. Los comandos presuponen que la raíz del proyecto está montada en `/repo` y es el directorio de trabajo.

```powershell
docker start asscii-lab
docker exec asscii-lab python medir/adaptadores/asscii/tests/pdf.py
docker exec asscii-lab lectores/bin/asscii demo.pdf --preset potato
docker exec -it asscii-lab lectores/bin/asscii demo.pdf --interactive
docker exec -it asscii-lab lectores/bin/asscii demo.pdf --layout --color
docker exec asscii-lab lectores/bin/asscii demo.pdf --mono --ppm lectores/demo-mono.ppm
docker exec asscii-lab sh -ec 'export PYTHONPATH="$PWD/lectores/wheel" OPENBLAS_NUM_THREADS=1; python medir/arena.py compilar; python medir/adaptadores/asscii/tests/test_asscii.py'
```

También se puede usar un contenedor efímero con el ejecutable Linux x86-64 y sus dependencias ya preparados.

```powershell
docker run --rm --memory 1g --cpus 2 -v "${PWD}:/repo:ro" -w /repo python:3.11-slim lectores/bin/asscii demo.pdf
```

## Compilación desde cero

Todos los comandos Unix parten de la raíz del repositorio. Usa un compilador C11, Python con NumPy para Arena y la distribución de fuentes completa de [MuPDF](https://mupdf.com/releases/) con sus dependencias en `lectores/mupdf/mupdf-1.28.7-source`. Con las bibliotecas estáticas de Arena preparadas, basta el último comando.

```sh
(cd lectores/mupdf/mupdf-1.28.7-source && make -j2 build=release HAVE_X11=no HAVE_GLUT=no libs)
python3 medir/arena.py compilar
```

Arena también compila otros lectores y puede descargar dependencias si detecta CMake o Cargo. Para compilar solo ASSCII con las mismas bibliotecas estáticas en Linux o macOS

```sh
M=lectores/mupdf/mupdf-1.28.7-source
mkdir -p lectores/bin
cc -std=c11 -O2 -Wall -I "$M/include" medir/adaptadores/asscii/*.c \
  "$M/build/release/libmupdf.a" "$M/build/release/libmupdf-third.a" -lm -o lectores/bin/asscii
```

La ruta comprobada en Linux x86-64 usa Python 3.11 y la biblioteca C compartida de la rueda PyMuPDF 2.3. Arena la busca en segundo lugar si faltan los archivos estáticos. El ejecutable enlaza directamente con libmupdf.so.28.7. No ejecuta Python para dibujar.

```sh
python3 -m pip install --only-binary=:all: --no-deps --target lectores/wheel PyMuPDF==2.3 numpy==2.3.5
export PYTHONPATH="$PWD/lectores/wheel" OPENBLAS_NUM_THREADS=1
python3 medir/arena.py compilar
```

En la máquina de prueba se extrajeron esas dos ruedas localmente tras verificar sus SHA-256. Para reproducir las herramientas en un contenedor nuevo se puede usar `python:3.11-slim` con los paquetes Debian `gcc libc6-dev procps time zlib1g-dev`. No se ha comprobado el enlace estático ni macOS.

## Uso

```sh
A=medir/adaptadores/asscii
B=lectores/bin/asscii
python3 "$A/tests/pdf.py"
"$B" demo.pdf --preset potato
"$B" demo.pdf --page 2
"$B" demo.pdf --cols 160 --rows 80 --zoom 2 --x 25 --y 4
"$B" demo.pdf --output pagina.txt --ppm pagina.ppm
"$B" demo.pdf > pagina.txt
"$B" demo.pdf --interactive
"$B" demo.pdf --layout --palette ansi16 --color > demo.ans
"$B" demo.pdf --layout --palette truecolor --ppm demo-rgb.ppm
"$B" demo.pdf --mixed --output mixta.txt
"$B" demo.pdf --layout --interactive
"$B" demo.pdf --reflow --interactive
"$B" demo.pdf --reflow --page 1 --cols 72 --output lectura.txt
```

### Vista mixta predeterminada en terminal

Desde PowerShell, con un PDF en la raíz y el contenedor iniciado, usa `docker exec -it asscii-lab lectores/bin/asscii documento.pdf --interactive`. La vista mixta se activa al iniciar el visor interactivo o escribir directamente en una terminal. Conserva la página tal cual si las letras caben. Si dos glifos comparten celda, reorganiza los bloques de texto e intercala las franjas gráficas del framebuffer según su altura original. Una franja continua se muestra entera. La posición relativa de las figuras es aproximada, sobre todo con varias columnas o fondos continuos.

Pulsa `m` para la vista mixta, `d` para el diseño original o `t` para alternar entre texto solo y la vista anterior. Confirma con Intro. En lectura y vista mixta, Intro avanza una pantalla y al final pasa a la página siguiente. `j` y `k` recorren pantallas de la página actual. `n`, `p`, `g 3`, `r` y `q` siguen disponibles. El visor ajusta el ancho y la altura a la terminal hasta los máximos del preset o de `--cols` y `--rows`. Sin interacción se entrega la página seleccionada completa.

Las opciones son `--mixed`, `--layout` y `--reflow`. Para exportar texto mixto por archivo o tubería, añade `--mixed`. Por compatibilidad, la redirección y `--output` conservan el diseño salvo opción explícita. El zoom, los desplazamientos gráficos, el PPM y Arena utilizan el diseño original.

MuPDF extrae los bloques en orden de contenido. ASSCII ajusta las palabras al ancho y une cortes con guion dentro de cada bloque. Puede quedar algún corte entre columnas o páginas. La vista mixta omite líneas sin glifos visibles en la cuadrícula, pero la extracción puede revelar texto parcialmente cubierto. No hay OCR. El texto escaneado se trata como imagen. Para leer solo la capa de texto, incluso si hay gráficos incompatibles, usa `--reflow`.

### Vista de diseño

Páginas desde 1. El zoom parte de la esquina superior izquierda. Los desplazamientos están en celdas de la vista ampliada. Los valores positivos avanzan a la derecha y hacia abajo. El visor añade cada vista a la terminal sin borrar las anteriores. Pulsa Intro tras cada orden. Usa `n`, `p`, `g 3`, `+`, `-`, `h j k l`, `r` para cambiar de preset y `q` para salir. Los avisos y controles van a stderr. Con solo `--ppm` se omite stdout.

| Preset | Máximo |
|---|---:|
| potato | 40 × 20 |
| standard (predeterminado) | 80 × 40 |
| hd | 160 × 80 |
| ultra-hd | 320 × 160 |
| cinematic | 640 × 320 |

Se supone una celda de ancho 1 y alto 2. El factor de ajuste es el mínimo de columnas/ancho y 2 × filas/alto. Se redondean las dimensiones al entero más próximo. Este PDF de 400 × 200 puntos se ajusta a 40 × 10 en POTATO. Salida real, sin los espacios finales

```text
 +------------------------------------+
 |                                    |
 |  ASSCII PDF Engine                 |
 |                                    |
 |                 ;+++++     /+\     |
 |          +++++; +@@@@@    //+\\    |
 |  ;+++++  @@@@@+ +@@@@@   /// \\\   |
 |  +@@@@@  @@@@@+ +@@@@@  ///   \\\  |
 |  ;+++++  +++++; ;+++++  //     \\  |
 +------------------------------------+
```

## Cómo se pierde el detalle

- `main.c` abre una vez, cuenta las páginas y carga solo la solicitada para cada dibujo. `ascii.h` define una matriz contigua de celdas, cada una con carácter, indicadores de texto y trazo, RGB de composición, opacidad y dos colores finales de 24 bits.
- `ascii_device.c` deriva un dispositivo de `fz_device`. MuPDF entrega las operaciones en orden mediante `fz_run_page` o el procesador de formularios descrito en la versión 0.7. Los archivos de texto solo usan 32–126 y LF. Se posiciona cada carácter por su origen y un desplazamiento de 0,35 em. Se simplifican diacríticos latinos, eñes, comillas y guiones. Los espacios dejan el fondo intacto. Los caracteres desconocidos y las colisiones de texto dan `?`. Si varios glifos consecutivos microscópicos del mismo tramo coinciden en la celda con escala proyectada inferior a 0,12, se estima su área de tinta. Un carácter aislado conserva su letra. Ampliar puede separar letras. El texto sigue la transformación aunque cada glifo permanece vertical. La lectura con `--reflow` se implementa por separado en `reflow.c`.
- `geometry.c` aplana cúbicas en coordenadas de celda hasta una segunda diferencia menor que 0,25 o profundidad 12. Estima distancia al segmento, grosor medio y orientación. Rellena con dos barridos por fila, cobertura horizontal fraccionaria y reglas par-impar o de devanado no nulo. La escala de tinta es ` .,:;=^(+txo$*X&@`. La composición mezcla los tres canales con alfa en orden de pintura. Una capa posterior puede ocultar texto.
- `image.c` registra en la caché de MuPDF una imagen derivada de `fz_image` con el número del objeto PDF. Cuando el intérprete llama a `fill_image`, se abre el flujo con `pdf_open_stream_number`. Cada uso de la imagen empieza a leer desde la primera fila, incluso si aparece varias veces con transformaciones distintas. El dispositivo usa `fz_read` por filas. Acumula sumas RGB y recuentos de 64 bits según la transformación de cada centro de muestra. Para celdas sin muestras al ampliar, calcula el centro inverso y ordena esas solicitudes por fila. El recorte se aplica al componer. La memoria propia depende de la cuadrícula y una fila. El tiempo puede crecer con todos los píxeles de la fuente.
- `ppm.c` es el único sitio donde se construye una imagen de página. Proyecta el carácter de cada celda usando una fuente bitmap de 8 × 8 y los dos colores de la celda. Cada bit selecciona una de las dos tintas. El PPM P6 conserva la proporción de página y usa muestreo por vecino más próximo. A resoluciones PPM muy pequeñas pueden perderse trazos de los glifos.

- `geometry.c` mantiene también la fase del guion a lo largo de cada subtrazado. Si un periodo proyectado ocupa menos de una celda, calcula la proporción de tinta del ciclo completo. El recorte de trazados usa los barridos del relleno y multiplica la cobertura de los recortes anidados.
- `shade.c` recoge los triángulos de `fz_process_shade` y calcula coordenadas baricéntricas en cuatro puntos por celda para mallas de tipos 4 a 7 y en el centro para los tipos 2 y 3. En pliegues superpuestos prevalece el último triángulo en cada muestra. En los sombreados de tipo 1 transforma el centro de la celda al dominio de la función e interpola los tres vértices del triángulo correspondiente de la rejilla de MuPDF. Evita recorrer todos los triángulos de cada repetición. La evaluación inicial de la rejilla aún puede agotar el tiempo.
- `pages.c` desactiva el mapa recursivo de MuPDF en PDF de más de 8192 páginas. Para la primera usa la búsqueda iterativa de la biblioteca. Para otros saltos sigue `Kids` y `Count`, guarda qué ancestros definen MediaBox, CropBox, Rotate y Resources, y copia esos atributos en una copia de la hoja si no están definidos allí. MuPDF sigue interpretando los contenidos. Se aprovechan los diccionarios del mismo flujo comprimido y se liberan objetos de la caché en lotes de unas 65 536 entradas. El índice temporal ocupa 28 bytes por entrada de la tabla de referencias en x86-64, más el mapa de punteros hasta la página solicitada. Se reconstruye en cada salto. Requiere referencias indirectas y tipos explícitos en el árbol, y depende de la estructura de `pdf_document` de MuPDF 1.28.7.
- `layers.c` compone grupos en matrices temporales de caracteres, aplica máscaras suaves de luminosidad o alfa y repite patrones sin solape. Mantiene una caché por página de hasta 128 teselas locales y 262 144 celdas en total. Reutiliza el contenido antes de componerlo si coinciden documento, identificador reutilizable, tamaño local, caja y paso, y proyecta los centros de destino con la matriz inversa y el paso del patrón. Las invocaciones anidadas aún pueden crecer exponencialmente.

## Alcance y límites

Las imágenes admitidas tienen 8 bits por componente, Gray o RGB sin máscara y Decode estándar. La ruta incluye datos crudos, Flate, RunLength y JPEG hasta 16 millones de píxeles. Para Flate se delegan en MuPDF los predictores 2 y 10–15 con columnas y componentes coincidentes. Se probaron datos crudos, Flate sin predictor y Flate con predictor 15. Los demás filtros admitidos y el resto de predictores están pendientes de prueba. No se aplica interpolación de alta calidad ni gestión ICC a las muestras.

**La lectura directa desde el archivo se aplica a imágenes XObject indirectas de los recursos de página** con DeviceGray o DeviceRGB de 8 bits, sin máscaras, con Decode estándar y sin filtro o con FlateDecode sin DecodeParms. La ruta depende de que MuPDF 1.28.7 conserve en su caché el objeto registrado. En el resto de casos, incluidos recursos privados de formularios e imágenes con predictor, MuPDF puede retener el flujo comprimido antes de llamar al dispositivo. ASSCII lo lee por filas con `fz_open_compressed_buffer` si es compatible. El flujo comprimido y las demás estructuras de MuPDF pueden agotar el presupuesto. El motor nunca pide un pixmap de página ni un pixmap de imagen como alternativa.

Se admiten Normal, Multiply, Screen, Difference, Hue y Luminosity aproximados en RGB. Hue conserva la luminosidad y saturación del fondo y Luminosity toma la luminosidad de la fuente. Se aproximan todos los grupos como aislados. Los extremos de línea, las uniones y la cobertura subcelda pierden precisión. Las fuentes sin mapas útiles pierden contenido. Las máscaras de pintura de un bit se acumulan por filas con el color actual. Se admiten datos sin comprimir, RunLength, Flate sin predictor y CCITT con el ancho declarado. Se rechazan recortes por máscara de imagen, texto o trazo, grupos knockout, otras fusiones y teselas solapadas o singulares. Una excepción, daño detectado, presupuesto agotado o página incompleta da error. No hay sustitución por una miniatura.

Límites internos de esta versión

- 512 MiB en el asignador de contexto, caché de 32 MiB dentro de ese presupuesto. No limita la RSS total del proceso.
- 4096 por eje, 1 048 576 celdas, PPM de lado máximo 4096. Las imágenes tienen hasta 1 000 000 por eje y 2^32 muestras de píxel.
- 128 estados gráficos, 512 entradas por patrón de guiones, 524 288 cruces por barrido y 150 millones de unidades de trabajo geométrico y de celdas. El presupuesto permite recorrer caminos de un millón de aristas sin eliminar el tope de memoria. Los ocho vectores temporales de cruces pueden alcanzar 64 MiB en total en x86-64. La decodificación por píxel y el trabajo interno de MuPDF quedan fuera de ese contador. Para documentos hostiles usa aislamiento, límites externos de memoria y timeout. El dispositivo no es una frontera de seguridad.

## PDF Arena

`lectores/bin/asscii fichero.pdf 1000 prefijo 1 2` utiliza la misma función de dibujo que la CLI en STANDARD y layout. El lado solo interviene al preparar el PPM. Cada página produce `prefijo_pN.ppm`. Se emiten los eventos JSON de `../comun.h`. El reloj de página incluye la carga, interpretación y conversión a glifos, y se detiene antes de escribir en disco. El evento de éxito se emite después de comprobar la escritura.

### Versión 0.9 ANSI 256 · 19 de diciembre de 2026

Pasaron 35 pruebas locales con el ejecutable instalado. En una pseudoterminal Linux se verificó la salida ANSI 256 predeterminada en diseño y vista mixta. Las capturas reconstruidas desde los escapes de Malla, Guiones, Babel (portada) y Ovillo usando los glifos del motor coinciden byte a byte con los datos RGB de sus PPM de Arena. Los 3200 caracteres se mantienen entre paletas en esos ejemplos.

Las siete sesiones seleccionadas terminaron sin errores en Docker con 1 GiB y dos CPU. Se probaron seis portadas y el zoom de Babel. No es una ronda de 13 sesiones ni una revisión visual oficial. Se usó una copia aislada de medición con los PDF originales y el comando

```sh
python medir/arena.py medir --lectores asscii --pdfs fractal abismo malla babel guiones ovillo --limite 60
```

La comparación local de paletas está en `out/asscii-09-ansi/paletas.html` y los registros en `resultados.jsonl` y `tests.log` del mismo directorio.

#### Ronda completa de ANSI 256

Después de la prueba parcial se repitieron las 35 pruebas locales y las 13 sesiones originales de los diez documentos. Pasaron las 35 pruebas y terminaron las 13 sesiones sin errores. Se usó el mismo binario que en las siete sesiones iniciales, con salidas PPM idénticas byte a byte en esas siete. Se verificó que cada PPM usa únicamente los índices fijos de xterm y como máximo dos colores por celda. La ronda en serie usó Docker Linux con 2 CPU, 1 GiB, semilla 860008013, STANDARD y lado máximo de 1000 px.

```sh
python medir/adaptadores/asscii/tests/test_asscii.py
python medir/arena.py medir --lectores asscii --limite 300
```

| Medida | 0.8 TrueColor | 0.9 ANSI 256 |
|---|---:|---:|
| Sesiones completadas | 13/13 | 13/13 |
| Suma del dibujo (s) | 460,245 | 423,721 |
| Suma de las sesiones (s) | 470,995 | 431,129 |
| Diferencia absoluta media RGB sobre 255 | 34,7 | 36,1 |

Una ronda por versión. La variación de tiempos no se puede atribuir solo a la paleta. La diferencia se calculó como en la revisión de 0.8 y aumentó en 12 de las 13 imágenes. Guiones y Ovillo siguen siendo los aciertos visuales más probables. Malla es dudosa. La valoración es local y no se ha enviado a Arena. El informe comparativo, las medidas y las capturas están en `out/asscii-09-ronda/`.

### Versión 0.8 RGB · 19 de diciembre de 2026

Las 34 pruebas locales pasaron, incluida la reconstrucción exacta de un PPM de Arena a partir de los caracteres, las secuencias TrueColor y la tabla de glifos. Se comprobó además la alternancia con `c` en una pseudoterminal Linux y la igualdad del PPM de Guiones entre la CLI y Arena.

La primera ronda RGB mostró un error de superposición en las mallas. Se corrigió el orden de los triángulos y se repitieron las 13 sesiones en serie con el mismo ejecutable final. Solo cambió el PPM de Malla entre esas dos rondas RGB. Para comparar con 0.7 se usó la última compilación con visor mixto. En ambas versiones el adaptador utilizó el diseño original y la misma resolución. Mismos diez PDF, semilla 860008013, Docker Linux, 2 CPU, 1 GiB y 300 segundos por sesión.

| Medida | 0.7 con visor mixto | 0.8 RGB final |
|---|---:|---:|
| Sesiones completadas | 13/13 | 13/13 |
| Suma del dibujo sin apertura | 414,219 s | 460,245 s |
| Diferencia absoluta media RGB sobre 255 | 82,9 | 34,7 |
| Guiones, mediana de dibujo en prueba aparte | 26,144 ms | 27,495 ms |
| Babel portada, mediana de dibujo en prueba aparte | 148,879 ms | 139,455 ms |
| Guiones, mediana de RSS máxima | 11 648 KiB | 11 776 KiB |
| Babel portada, mediana de RSS máxima | 15 360 KiB | 17 536 KiB |

El tiempo de dibujo subió un 11,1 % en esta comparación. Hay variación entre rondas. Para las medianas se alternaron los dos ejecutables con cinco mediciones por versión después de un calentamiento, usando el evento de página y GNU time para la RSS. En Linux el campo RSS del medidor de Arena no es fiable.

La diferencia RGB bajó en las 13 imágenes. Se redujo cada PPM a la dimensión de la miniatura WebP publicada, con lado mayor de 480 px. Se usó la referencia de Arena donde existía y la salida aceptada de LaminaPDF en los demás casos. Cada sesión pesa igual. La métrica es descriptiva y depende de la compresión y el escalado. El cambio incluye la corrección de las mallas. No hay un umbral oficial de aprobación. Guiones y Ovillo son las dos candidatas más claras. Malla conserva los pliegues principales, pero pierde detalle fino. Los aciertos visuales siguen pendientes de revisión externa.

Informe local en `out/asscii-08-ronda/informe.html`. En el mismo directorio están los PPM de `medidas/`, el registro de Arena `resultados.jsonl`, la comparación `revision.json` y las muestras alternadas `paired.json`. El comando en la copia de medición fue `python medir/arena.py medir --lectores asscii --limite 300`.

### Versión 0.7 · Ronda completa del 19 de diciembre de 2026

Las 13 sesiones originales de los 10 PDF terminaron con el mismo ejecutable 0.7 y produjeron imágenes de glifos en blanco y negro. Se comprobó cada PNG contra el PPM de la sesión. La suma de tiempos de dibujo fue de 472,114 s y la de sesiones fue de 479,684 s. Una ejecución en serie, Docker Linux, dos CPU, 1 GiB, semilla 860008013, STANDARD y lado máximo de 1000 px. La lectura de RSS de Arena en Linux no es válida en esta máquina.

Con los documentos originales en `out/` y las dependencias de Arena disponibles, el comando usado en una copia de trabajo aislada fue `python medir/arena.py medir --lectores asscii --limite 300`. El registro local está en `out/asscii-07-ronda/resultados.jsonl` y la comparación visual en `out/asscii-07-ronda/informe.html`.

| Sesión | Dibujo (s) | Observación visual |
|---|---:|---|
| Fractal | 0,137 | Desaparecen las rosetas pequeñas |
| Gigapixel | 94,936 | Se pierde el tramado diagonal |
| Abismo | 11,801 | Se confunden la rejilla y las etiquetas |
| Malla | 8,931 | Cuesta distinguir los pliegues superpuestos |
| Infinito 1 | 2,467 | Se lee el número, el fractal queda disperso |
| Babel 1 | 0,021 | Se pierden los triángulos |
| Oráculo | 68,795 | Faltan filamentos y discos |
| Firmamento | 236,419 | Se pierde la espiral de estrellas |
| Guiones | 0,028 | Se conservan las bandas y los claros periódicos |
| Ovillo | 5,730 | Se distinguen seis lóbulos, simetría y densidad variable |
| Infinito 982335 | 27,440 | Número correcto, textura perdida |
| Infinito 999999 | 15,387 | Colisión en el total de páginas y fractal disperso |
| Babel 2 | 0,024 | Aparece el cruce, faltan los motivos interiores |

Estimación local de revisión visual, sin dictamen de Arena. Aceptando Ovillo y, con más dudas, Guiones en monocromo, sumarían 2/13 y 5,757 s de dibujo válido. Al insertar esa cifra en la [tabla del 18 de diciembre](https://github.com/devruso-php-caca/pdf-arena/blob/30b2949b19ce1a48146c0f6bf7c404f361144f55/docs/datos.js) saldría el puesto 17 de 19 lectores con mediciones, incluido ASSCII. Con un solo acierto quedaría 19.º. El desempate depende de tiempos de máquinas distintas. Los [veredictos de Arena](https://github.com/devruso-php-caca/pdf-arena/blob/30b2949b19ce1a48146c0f6bf7c404f361144f55/medir/veredictos.json) emplean revisión humana. Esta proyección no se ha enviado al proyecto.

### Versión 0.7 · Fractal

> 48,828,125 rosettes. A generous allowance of 3,200 characters.

La portada original de once niveles terminó en PDF Arena con límite externo de 40 s, dos CPU, 1 GiB de contenedor y el mismo presupuesto de 150 millones de unidades de trabajo. En una copia de diagnóstico de 0.6, las capas y los recortes consumían 143 014 400 de esas unidades antes de abortar. Esa cifra mide trabajo contabilizado por el dispositivo, no tiempo de CPU.

| Semilla | Prueba | Apertura (s) | Dibujo (s) | Sesión (s) |
|---:|---|---:|---:|---:|
| 860008013 | Arena, portada original | 0,081629 | 0,209015 | 0,440 |
| 211235 | Adaptador directo, segundo PDF original | 0,012542 | 0,067069 | — |

Una muestra por ejecución. Los dos PPM fueron idénticos. En la segunda ejecución GNU time midió 14 336 KiB de RSS máxima. La CLI y la compilación instrumentada reprodujeron el PPM de Arena. Se reconstruyeron sus 3 000 000 bytes RGB a partir del texto de 80 × 40 y la fuente incluida.

**Cómo se reutilizan los formularios.** En páginas transparentes sin anotaciones, widgets ni CropBox explícito o heredado, `forms.c` usa el analizador léxico de MuPDF para comprobar si el contenido solo coloca y compone objetos. Admite `q Q cm Do gs` y estados gráficos limitados a opacidad, mezcla y máscara. En ese caso usa `pdf_new_run_processor` con un manejador de formularios. El resto de páginas sigue por `fz_run_page`.

Los grupos de transparencia aislados con recursos propios que cumplen esas condiciones se interpretan una vez por página y objeto en una cuadrícula local transparente de las mismas dimensiones que la salida ASCII. El operador de imagen del intérprete permite aplicar la matriz, la máscara y la mezcla en cada colocación. El objeto `fz_image` transporta celdas, sin búfer de píxeles. Se promedian cuatro muestras de opacidad y tinta por celda de destino. Cuando se encuentra texto, se vuelve a interpretar el grupo en las coordenadas originales para conservar los caracteres. Los límites son 64 entradas, 24 niveles de procesador y 4 194 304 celdas acumuladas de caché. Los ciclos detectados y los límites alcanzados devuelven un error.

Una copia de diagnóstico registró 11 matrices de formulario para 51 colocaciones, incluidas 40 reutilizaciones. Su PPM coincidió con el del binario sin trazas. También se verificó la exportación de Fractal a 640 × 320 caracteres ASCII en CINEMATIC. Arena mantuvo STANDARD, 80 × 40. Las diez portadas del ensayo acotado de 0.7 coincidieron entre la CLI y Arena. Frente a 0.5 solo cambió el PPM de Fractal.

La caché aproxima la cobertura. Los contornos se suavizan tras varios niveles y ampliar un grupo reutilizado puede mostrar su cuadrícula. Los objetos que requieren recursos heredados ausentes en su propio diccionario pueden fallar. La galería local de `out/asscii-v7/galeria/index.html` reúne 13 sesiones terminadas a escala original entre 0.4 y 0.7, sin dictamen de corrección visual ni ronda única con el mismo binario. El registro de Fractal está en `out/asscii-v7/medir/resultados.jsonl`.

Para repetir solo esta sesión con el motor compilado, dentro del contenedor preparado y desde la raíz

```sh
export PYTHONPATH="$PWD/lectores/wheel" OPENBLAS_NUM_THREADS=1
R=out/repeticion-07
mkdir "$R" && mkdir -p "$R/medir" "$R/lectores/bin" "$R/out" || exit 1
cp medir/arena.py "$R/medir/"
cp lectores/bin/asscii "$R/lectores/bin/"
python3 generar.py fractal --semilla 860008013 --out "$R/out" || exit 1
cd "$R" || exit 1
timeout 55 python3 medir/arena.py medir --pdfs fractal --lectores asscii --limite 40
lectores/bin/asscii out/singularidad_fractal.pdf --output fractal.txt --ppm fractal.ppm
cmp fractal.ppm out/medidas/asscii_fractal_p1.ppm
```

### Versión 0.6 · Gigapixel

> 2 billion pixels. 3200 characters. Perfectly reasonable.

El generador original produjo un PDF de 2 660 460 222 bytes en 206,4 s, con un pico de 273 076 KiB de RSS al generarlo. La imagen RGB de 46 341 × 46 341 contiene 2 147 488 281 píxeles, equivalentes a 6 442 464 843 bytes. Cada fila ocupa 139 023 bytes. Se leyó el flujo completo sin reducir los parámetros del generador. El lado de salida de 1000 px solo interviene al dibujar los glifos del PPM.

Arena registró 0,007277 s de apertura, 65,653725 s de dibujo y 65,786 s de sesión para Gigapixel. En una segunda ejecución con la CLI limitada a 192 MiB de espacio virtual, GNU time midió 86,00 s y 9600 KiB de RSS máxima. La RSS de Arena en Linux sigue sin ser válida. El PPM de la CLI coincidió byte a byte con el de Arena. También se reconstruyeron sus 3 000 000 bytes RGB desde los 3200 caracteres y la tabla de glifos.

El reintento de Fractal terminó con `operation budget exceeded` a los 5,778 s, antes del límite externo de 40 s. MuPDF avisó de un procesador sin cerrar al abortar. No se generó una imagen parcial. Las demás sesiones originales proceden de las pruebas de 0.4 y 0.5.

En las pruebas sintéticas de 1024 y 8192 píxeles de lado, GNU time midió respectivamente 8836 y 8908 KiB de RSS del lector. El PPM del Gigapixel reducido a 4096 coincidió byte a byte con el de 0.4. Las pruebas nuevas comprueban la reutilización del mismo objeto, el reflejo, los datos crudos, un filtro en un array y el rechazo de datos descomprimidos sobrantes.

Los registros están en `out/asscii-v6/medir/resultados.jsonl`. La galería `out/asscii-v6/galeria/index.html` combina el último intento de cada sesión en las versiones 0.4, 0.5 y 0.6. Es un historial de desarrollo sin puntuación visual oficial. Se usó un directorio de trabajo dentro del contenedor para el PDF grande. Para repetir solo Gigapixel después de compilar, en Linux con GNU time, NumPy y espacio libre suficiente

```sh
export PYTHONPATH="$PWD/lectores/wheel" OPENBLAS_NUM_THREADS=1
G=$(mktemp -d) || exit 1
mkdir -p "$G/lectores/bin" "$G/medir" "$G/out"
cp medir/arena.py "$G/medir/"
cp lectores/bin/asscii "$G/lectores/bin/"
timeout 450 python3 generar.py gigapixel --semilla 860008013 --out "$G/out" || exit 1
cd "$G" || exit 1
timeout 315 python3 medir/arena.py medir --pdfs gigapixel --lectores asscii --limite 300
(ulimit -v 196608; /usr/bin/time -v timeout 300 lectores/bin/asscii out/singularidad_gigapixel.pdf --output gigapixel.txt --ppm gigapixel.ppm)
cmp gigapixel.ppm out/medidas/asscii_gigapixel_p1.ppm
```

### Versión 0.5 · Infinito

Un millón de páginas y otro millón de marcadores. Las tres sesiones terminaron en Arena local con un límite de 100 s por sesión, Linux, dos CPU, 1 GiB de contenedor y 512 MiB de asignador. El fractal se ve muy tenue. Falta el veredicto visual. Las ocho sesiones originales de 0.4 pertenecen a la medición anterior. En el ensayo acotado de 0.5 las diez portadas coincidieron byte a byte entre CLI y Arena y con los PPM de 0.4. Los registros de ese ensayo están en `out/asscii-v5/reducidos/medir/resultados.jsonl`.

| Sesión | Página | Abrir (s) | Dibujar (s) | Total (s) |
|---|---:|---:|---:|---:|
| Portada | 1 | 2,982 | 9,974 | 13,111 |
| Aleatoria | 982 335 | 1,937 | 41,677 | 43,770 |
| Honda | 999 999 | 3,400 | 45,982 | 49,600 |

Con 0.4 la portada agotó la memoria en 11,474 s. El primer prototipo de 0.5 agotó el presupuesto de trabajo en la prueba de 10 000 páginas. El muestreo directo del sombreado permitió mantener el límite de 150 millones. Los PPM finales de las páginas 1, 8000 y 10 000 de ese ensayo coincidieron byte a byte con la búsqueda iterativa de MuPDF usando el mismo dispositivo. El mapa recursivo de MuPDF había dado un error de ciclo en esa prueba. La página 10 000 coincidió también con la compilación instrumentada de ASSCII. También se ensayan herencia, giro, saltos entre ramas y rechazo de ciclos en un árbol sintético de 8200 páginas.

`tests/compact.py` ejecuta el generador del repositorio con archivos temporales para las agrupaciones de objetos y un vector compacto para las posiciones. Solo interviene al preparar los PDF de ensayo. En 10 000 páginas con semilla 84721, `cmp` confirmó que produce los mismos bytes que `generar.py`. En el millón se utilizó solo la variante compacta. El PDF pesa 338 443 149 bytes y GNU time midió 669 228 KiB de RSS máxima durante la generación. La RSS de Arena en Linux sigue sin ser válida. El registro y la galería locales están en `out/asscii-v5/medir/resultados.jsonl` y `out/asscii-v5/galeria/index.html`.

Para repetir en el contenedor preparado con el motor compilado y una carpeta nueva, desde la raíz del proyecto. La variante compacta necesita más de 1500 descriptores de archivo disponibles y espacio para los temporales.

```sh
export PYTHONPATH="$PWD/lectores/wheel" OPENBLAS_NUM_THREADS=1
R=out/repeticion-05
mkdir "$R" && mkdir -p "$R/medir" "$R/lectores/bin" "$R/out" || exit 1
cp medir/arena.py "$R/medir/"
cp lectores/bin/asscii "$R/lectores/bin/"
timeout 340 python3 medir/adaptadores/asscii/tests/compact.py infinito --semilla 860008013 --out "$R/out" || exit 1
cd "$R" || exit 1
timeout 310 python3 medir/arena.py medir --pdfs infinito --lectores asscii --limite 100
```

### Versión 0.4 · documentos a escala original

Ensayo local en Linux con MuPDF 1.28.7, Docker con dos CPU y 1 GiB, semilla 860008013 y valores predeterminados del generador. Ocho sesiones de nueve intentadas produjeron un PPM no uniforme de 1000 × 1000 a partir de 80 × 40 caracteres. Arena tiene trece sesiones. No se asignó veredicto visual. Se indica el último intento de cada sesión, incluidos los fallos. Algunas pruebas se ejecutaron a la vez, así que los tiempos de pared también reflejan la carga del equipo. No se usa la RSS de Arena por la diferencia de unidades en Linux.

| Sesión | Página (s) | Sesión (s) | Límite (s) |
|---|---:|---:|---:|
| Abismo | 24,887 | 24,944 | 80 |
| Malla | 30,739 | 30,812 | 80 |
| Babel | 0,249 | 0,417 | 20 |
| Babel zoom | 0,162 | 0,256 | 20 |
| Oráculo | 60,286 | 60,413 | 300 |
| Firmamento | 236,025 | 236,150 | 300 |
| Guiones | 0,024 | 0,088 | 80 |
| Ovillo | 4,491 | 4,545 | 80 |
| Fractal | Error de presupuesto | 30,293 | 32 |

- En Malla el asignador rechazó una petición de 166 962 595 bytes con el tope anterior de 256 MiB. Se elevó el tope general a 512 MiB. Abismo conserva mejor la cuadrícula al estimar la tinta de grupos de letras microscópicas y de trazos muy finos. Persisten colisiones de texto.
- Los dos primeros intentos de Babel superaron 18 s. Ahora, cuando la escala de la matriz cae por debajo de 0,0001, el dispositivo puede volver a interpretar una tesela con una matriz local para reducir la pérdida de precisión. Se aplica a patrones reutilizables con color, recursos propios y sin fusión. Si la vista cabe en la primera repetición se conserva el detalle al zoom de la vista. Las dos páginas coincidieron byte a byte con la compilación instrumentada.
- Fractal agotó los 150 millones de unidades de trabajo antes del timeout externo. No produjo PPM y MuPDF avisó de un procesador sin cerrar al abortar. Quedan pendientes Gigapixel y las tres sesiones de Infinito a escala original por el coste de memoria. El ensayo acotado de diez portadas sí completó las diez comparaciones de PPM entre la CLI y Arena en 0.4.

Los intentos quedan en `out/asscii-v4/medir/resultados.jsonl`, la galería en `out/asscii-v4/galeria/index.html` y el ensayo acotado en `out/asscii-v4/reducidos/`. Para repetir las sesiones seleccionadas tras compilar, desde la raíz en el contenedor limitado y con una carpeta nueva

```sh
export PYTHONPATH="$PWD/lectores/wheel" OPENBLAS_NUM_THREADS=1
R=out/repeticion-04
mkdir "$R" && mkdir -p "$R/medir" "$R/lectores/bin" "$R/out" || exit 1
cp medir/arena.py "$R/medir/"
cp lectores/bin/asscii "$R/lectores/bin/"
for p in abismo malla babel oraculo firmamento guiones ovillo fractal
do
  python3 generar.py "$p" --semilla 860008013 --out "$R/out" || exit 1
done
cd "$R" || exit 1
python3 medir/arena.py medir --lectores asscii --pdfs babel --limite 20
python3 medir/arena.py medir --lectores asscii --pdfs abismo malla ovillo guiones --limite 80
python3 medir/arena.py medir --lectores asscii --pdfs oraculo firmamento --limite 300
python3 medir/arena.py medir --lectores asscii --pdfs fractal --limite 32
```

### Versión 0.3 · comparativa de página

El motor agrupa ocho barridos por recorrido del trazado, aproxima las curvas pequeñas por cuerdas y estima las franjas de menos de media celda por su altura cuando caben en una fila. Descarta trazos fuera de la vista, evita subdividir curvas fuera de la banda activa y acota cada diagonal por fila. Ajusta la orientación a la proporción 1 × 2 de la celda. La escala de 17 signos está ordenada por la tinta de la fuente incluida. Otra fuente de terminal puede cambiar el contraste. Las mallas acumulan cobertura en cuatro puntos por celda y cuentan una sola vez los bordes compartidos. Las superposiciones entre triángulos se aproximan con la primera muestra que cubre cada punto.

Comparación local en el mismo contenedor de Linux, con los PDF de la prueba de 0.2, dos CPU, 1 GiB y MuPDF 1.28.7. Mediana de tres ejecuciones alternadas por versión, salvo las tres filas marcadas con un asterisco, que tienen una sola muestra. Se usa el evento de página del adaptador en milisegundos. Incluye la conversión a PPM y excluye apertura y escritura. Las diferencias pequeñas pueden deberse al ruido de la máquina.

| Portada | 0.2 (ms) | 0.3 (ms) |
|---|---:|---:|
| Guiones completo | 53,74 | 21,05 |
| Ovillo completo | 3517,49 | 3005,27 |
| Ovillo reducido | 155,08 | 117,03 |
| Fractal reducido | 254,16 | 212,64 |
| Abismo reducido | 22,11 | 21,49 |
| Malla reducida | 29,93 | 25,68 |
| Infinito reducido | 218,45 | 203,33 |
| Babel reducido | 12,62 | 12,74 |
| Gigapixel reducido * | 601,26 | 376,19 |
| Oráculo reducido * | 582,68 | 606,71 |
| Firmamento reducido * | 5417,00 | 5399,67 |

Una compilación temporal con trazas registró dos aciertos de caché en Babel de tres pisos y ocho en el de seis. En tres pisos el tiempo quedó prácticamente igual. En la prueba separada de Arena con los parámetros originales, Guiones y Ovillo terminaron en 0,129 y 3,746 segundos de sesión. Fractal, Babel y Oráculo agotaron 12 segundos cada uno. Los otros cinco originales siguen pendientes. No se asignó veredicto visual.

En esta copia local, `out/asscii-v3/` contiene las muestras en `times.json`, las capturas en `galeria/index.html` y los registros de Arena en `arena/medir/resultados.jsonl`. El comando de `arena_smoke.py` de la sección siguiente sigue disponible para reproducir los casos acotados con el binario actual.

### Resultado de 0.2 · diez portadas

Linux x86-64, GCC 14.2, MuPDF 1.28.7 y Docker limitado a 2 CPU y 1 GiB. La prueba genera los documentos con semilla 764228 en un directorio nuevo, ejecuta Arena solo para ASSCII y comprueba que la salida local coincide byte a byte con cada PPM. Genera PNG sin pérdidas y TXT en `captures/`. No mezcla las mediciones con las del repositorio. Requiere el binario compilado y NumPy. Desde la raíz, dentro del contenedor preparado

```sh
export PYTHONPATH="$PWD/lectores/wheel" OPENBLAS_NUM_THREADS=1
python3 medir/adaptadores/asscii/tests/arena_smoke.py out/otra-prueba
```

Los diez PPM del ensayo acotado fueron no uniformes e idénticos a los de la CLI. No se asignó veredicto visual. Los tiempos son de sesión, con límite de 15 segundos. Registro local en `out/asscii-v2/run/medir/resultados.jsonl`.

| Portada | Parámetros del ensayo | Sesión (s) |
|---|---|---:|
| Fractal | Profundidad 2 | 0,480 |
| Gigapixel | Lado 4096 | 2,674 |
| Abismo | 4 niveles | 0,116 |
| Malla | Rejilla 100 × 100 | 0,145 |
| Infinito | 128 páginas, fractal de profundidad 2 | 0,380 |
| Babel | 3 pisos | 0,120 |
| Oráculo | 100 iteraciones | 0,709 |
| Firmamento | 450 iteraciones, trampas desde la 400 | 5,561 |
| Guiones | Valores originales, 999 líneas | 0,142 |
| Ovillo | 18 000 agujas | 0,321 |

En una segunda prueba con los parámetros originales y límite de 12 segundos, Ovillo completó 333 334 agujas en 4,739 s de sesión y 4,628176 s de página. Fractal (12,012 s), Babel (12,011 s) y Oráculo (12,006 s) alcanzaron el límite. Registro en `out/asscii-v2/full/medir/resultados.jsonl`. No se probaron las dimensiones originales de los otros cinco documentos. También se verificaron las páginas 1, 64 y 128 del Infinito reducido en una sola apertura. La galería local de `out/asscii-v2/galeria` muestra Ovillo completo en lugar de la versión de 18 000 agujas.

### Historial de 0.1

Para repetir la primera prueba con los parámetros predeterminados de tres documentos y un Gigapixel **reducido**, usa una copia de pruebas sin PDFs anteriores. Arena añade registros a su JSONL. No mezcles el ensayo reducido con resultados oficiales.

**No lo ejecutes en la raíz de PDF Arena:** estas órdenes sobrescriben los PDFs de `out/` y añaden registros a `medir/resultados.jsonl`. Para un ensayo aislado, usa `python3 medir/adaptadores/asscii/tests/arena_smoke.py DIRECTORIO_NUEVO`.

```sh
for p in fractal guiones oraculo; do python3 generar.py "$p" --semilla 764228; done
python3 generar.py gigapixel --lado 4096 --semilla 764228
python3 medir/arena.py medir --lectores asscii --pdfs fractal guiones oraculo gigapixel --limite 10
```

Medición local del 18 de diciembre de 2026 sobre PDF Arena 1bd8a36, Linux en Docker Desktop, dos CPU como máximo, 1 GiB, GCC 14.2 y MuPDF 1.28.7. Se copiaron el orquestador y el binario a `lectores/lab` para aislar las mediciones. Allí quedan `medir/resultados.jsonl`, los PDFs y `out/medidas`. El motor nunca lee la semilla. No se editó el registro compartido ni se emitió un veredicto visual.

| Portada | Apertura (s) | Página (s) | Sesión (s) | CPU (s) | Resultado |
|---|---:|---:|---:|---:|---|
| Fractal | 0,024548 | — | 0,111 | 0,019 | Error de fusión o knockout |
| Gigapixel 4096² | 0,022998 | 2,333929 | 2,425 | 0,546 | PPM 1000² generado |
| Oráculo | 0,027143 | — | 10,006 | 9,924 | Límite de tiempo |
| Guiones | 0,020150 | — | 0,068 | 0,017 | Trazo discontinuo rechazado |

Los dos rechazos también dieron el aviso de MuPDF `dropping unclosed PDF processor` al abortar la interpretación. El registro de Arena usa la conversión de RSS de macOS. En Linux devuelve aquí 0,0 MB por la diferencia de unidades. Se ha conservado ese registro sin tomarlo como medida válida. No se ejecutaron Gigapixel completo, Abismo, Malla, Infinito, Babel, Firmamento ni Ovillo.

## Pruebas

```sh
python3 medir/adaptadores/asscii/tests/test_asscii.py
# Opcional en Linux con GNU time y timeout, dentro de un contenedor limitado
timeout 125 python3 medir/adaptadores/asscii/tests/large.py 1024 8192 46341
```

Veintiséis pruebas correctas con el binario normal y con el código propio instrumentado mediante GCC con AddressSanitizer, UndefinedBehaviorSanitizer y float-cast-overflow. La biblioteca compartida externa no estaba instrumentada. La prueba PPM reconstruye todos los bytes RGB desde el texto y la tabla de glifos, y compara además la salida local con la de Arena. Se comprueban también recortes, guiones, máscaras, fusiones, mosaicos, degradados, texto, curvas, imágenes dañadas, dimensiones, varias páginas y navegación básica.

Prueba sintética anterior a 0.6 con dos franjas RGB y compresión Flate. Se verifica la matriz completa. La RSS procede de GNU time y el tiempo incluye el proceso de lectura, sin generar el PDF.

| Lado | RGB sin comprimir (bytes) | PDF (bytes) | RSS pico (KiB) | Segundos |
|---:|---:|---:|---:|---:|
| 1024 | 3 145 728 | 17 091 | 8728 | 0,10 |
| 8192 | 201 326 592 | 910 987 | 9600 | 0,47 |
| 46 341 | 6 442 464 843 | 28 196 203 | 36 096 | 14,62 |

## Licencias

El código propio sigue la [MIT del repositorio](../../../LICENSE). [font8x8_basic.h de Daniel Hepper](https://github.com/dhepper/font8x8/blob/master/font8x8_basic.h) se declara de dominio público y se incluye como `font.h` con datos constantes sin signo. [Artifex ofrece MuPDF bajo AGPLv3 o licencia comercial](https://artifex.com/licensing/). La MIT del código propio no cubre por sí sola el ejecutable enlazado. Antes de redistribuir o desplegar el conjunto revisa las condiciones aplicables, incluido el suministro de código fuente correspondiente y avisos, o la licencia comercial. Las dependencias locales y el binario quedan fuera del control de versiones.
