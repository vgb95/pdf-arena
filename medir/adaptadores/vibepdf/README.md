# vibe-pdf

**El mejor peor lector de PDFs del mundo.**

`vibe-pdf` dibuja de verdad, con MuPDF 1.28.7 como motor, y cuando le dejas terminar el
resultado coincide píxel a píxel con `mupdf.c`. Lo malo no es el dibujo: es el camino. En
la arena cada página de 1000 × 1000 se parte en **62.500 baldosas de 4 × 4** y cada
baldosa se dibuja en un **proceso nuevo** que reabre el PDF desde cero, renderiza la
página **entera** y tira el 99,96 % del resultado para quedarse con su trocito. Es una
forma de leer tan válida como cualquier otra, si por «válida» entendemos «que la
especificación no prohíbe».

No hay esperas artificiales, ni nombres de fichero privilegiados, ni semillas, ni atajos
por monstruo. Todo el tiempo (y la CPU, y la RAM) se va en trabajo real mal organizado.
La dignidad, como el tiempo de reloj, es lo que se sacrifica.

## Qué hace con una página

1. **Comprobación de integridad.** Lee el fichero entero byte a byte y calcula una huella
   FNV-1a de 64 bits. Por si acaso.
2. **Abrir tres veces.** Abre el documento, cuenta sus páginas y lo tira; lo repite dos
   veces más. La tercera tampoco se queda: el padre no necesita el documento para nada.
   Es puro rigor.
3. **Baldosas.** Divide cada página en baldosas de 4 × 4 píxeles (las del borde pueden ser
   más pequeñas): 62.500 en una página de 1000 × 1000. El padre no carga la página antes
   de repartirla; sería trabajo solitario, y aquí la desgracia es colectiva. El primer
   peón que termina comunica el tamaño de la página y cuántas baldosas hay; hasta
   entonces los demás ya están dibujando. Si algún peón se adelantó a una baldosa que no
   existe, muere en silencio: sobraba el viaje.
4. **Un peón por baldosa.** Por cada baldosa lanza un proceso hijo (`vibepdf --peon ...`):
   - crea un contexto de MuPDF nuevo;
   - reabre el PDF;
   - carga la página y la dibuja completa a 1000 px de lado mayor;
   - escribe en un fichero temporal solo sus 4 × 4 píxeles (o los que le toquen);
   - muere.
5. **Varios peones a la vez.** El número por defecto depende de la RAM del equipo:
   6 en equipos de 28 GB o más, 4 desde 12 GB, 2 desde 8 GB y 1 con menos. En gigapixel
   cada peón ocupa unos 2,6 GB: 6 peones son unos 15,5 GB de huella de grupo, por debajo
   del tope de 24 GB de la arena; 4 peones son unos 10 GB.
6. **Montaje.** El padre pega cada baldosa en su sitio. La página solo se da por terminada
   cuando están las 62.500. El PPM se escribe fuera del tiempo medido, como en todos los
   adaptadores.

El resultado es exactamente un recorte del render de MuPDF, así que **el dibujo es
correcto** cuando se le deja terminar (y con las mismas limitaciones heredadas de MuPDF:
por ejemplo, Babel ×10²⁰ sale con `Overly large image` y los guiones finísimos se
promedian como en MuPDF). En una página de 1000 × 1000 son 62.500 procesos y 62.500
renderizados completos; en gigapixel, unos 2,5 GB de PDF leídos y un render de 29 s por
cada baldosa de 4 × 4 píxeles. En la práctica, con el límite de 5 minutos de la arena no
le da tiempo a terminar ninguna página, pero la CPU acumulada por sesión es de récord.

## Compilar y usar

Con las bibliotecas de MuPDF 1.28.7 en `lectores/mupdf/` (ver
[El Puntillista](../puntillista/README.md)), desde la raíz del repositorio:

```sh
python3 medir/arena.py compilar
python3 generar.py babel
python3 generar.py guiones
```

Para ver una página en condiciones normales (una sola baldosa, un solo peón):

```sh
VIBEPDF_BALDOSA=2000 VIBEPDF_TRABAJADORES=1 \
  lectores/bin/vibepdf out/singularidad_babel.pdf 1000 out/babel 1 2
```

Uso normal, el de la arena (sin variables de entorno):

```sh
lectores/bin/vibepdf out/singularidad_guiones.pdf 1000 out/guiones 1
```

El protocolo de entrada y salida es el de [`comun.h`](../comun.h): una línea JSON por
paso (`motor`, `abrir`, `pagina` o `error`). Variables de entorno solo para depurar o
para las pruebas; la arena no define ninguna:

- `VIBEPDF_BALDOSA`: lado de la baldosa en píxeles (por defecto 4; rango 1-2000).
- `VIBEPDF_TRABAJADORES`: número de peones simultáneos (por defecto, según la RAM).
- `VIBEPDF_PROGRESO`: si es mayor que 0, escribe el avance en stderr cada N baldosas.

`SIGTERM` o `SIGINT` paran la página en curso, matan a los peones y limpian el directorio
temporal; el proceso termina con código 143 en menos de un segundo.

## Pruebas

Con `lectores/bin/mupdf` y `lectores/bin/vibepdf` compilados, NumPy y Python 3:

```sh
python3 medir/test_vibepdf.py -v
```

Las pruebas generan PDFs pequeños con el escritor de `generar.py` (varias semillas, tamaños
raros, rotaciones, imágenes, transparencia y `/UserUnit`) y comprueban que el resultado a
baldosas coincide píxel a píxel con `lectores/bin/mupdf`, además de la interrupción limpia
con `SIGTERM`.

## Interfaz web

`web.py` levanta un servidor local mínimo (solo biblioteca estándar de Python) con una
interfaz en HTML y canvas. Si no se le pasa ningún PDF, crea un PDF de demostración de 24
páginas; también se le puede pasar cualquier PDF:

```sh
python3 medir/adaptadores/vibepdf/web.py
# o:
python3 medir/adaptadores/vibepdf/web.py /ruta/a/tu.pdf
```

Abre `http://127.0.0.1:8097/` en el navegador. La interfaz usa el mismo adaptador en modo
aburrido interno (una baldosa de 2000 px y un peón) para que se pueda ver algo, pero la
experiencia es la prometida:

- **Nunca sabes qué te espera en la siguiente página.** Tampoco al pulsar Anterior; la
  linealidad es un privilegio que aquí no se concede.
- El **zoom** interpreta la escala con libertad creativa: `+` y `−` escogen aumentos que
  no siempre recuerdan, y **Zoom loco** multiplica por lo que le parezca oportuno.
- El **progreso de lectura** es optimista: empieza en el 100 % y va descendiendo según
  avanzas. Una forma de leer la vida.
- El **índice** sigue un criterio editorial propio (barajado; cada entrada, eso sí, lleva
  a la página que anuncia).
- El buscador busca con mucha confianza y encuentra poco.
- **Ir a** y el interruptor **Modo aburrido** son la puerta de salida honrada: con el modo
  aburrido activado, Siguiente y Anterior van a la página siguiente y anterior, el zoom
  suma y resta, el índice se ordena y la barra de progreso mira hacia delante. Es
  exactamente tan emocionante como suena.

El servidor no gasta nada en dependencias y acepta `--puerto N` y `--host`. Los PDFs
pesados pueden tardar; esta interfaz usa el modo rápido del adaptador, no las 62.500
baldosas.

## Qué esperar en la arena

Con los valores por defecto y el límite de 5 minutos, `vibepdf` agota el tiempo en las
sesiones que intenta dibujar (Babel ×10²⁰ falla al momento con el `Overly large image` de
MuPDF, como corresponde) y acumula toda la CPU de sus peones. No es un fallo ni un N/A:
es el diseño, y en esta casa el diseño se llama constancia. Cuando el mantenedor ejecute
la ronda oficial, la web de resultados dirá lo que diga la medición; este PR no toca
`medir/resultados.jsonl` ni `docs/`.

## Licencia y créditos

El código de `vibepdf` se aporta bajo la licencia MIT del repositorio. Se enlaza
estáticamente con MuPDF 1.28.7 (Artifex Software), publicado bajo GNU AGPL v3; el binario
resultante queda sujeto a AGPL v3. MuPDF es solo el motor que dibuja cada baldosa; toda la
mala idea de trocear y reabrir es de `vibepdf`.
