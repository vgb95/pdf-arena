# Anacleto

**El mejor mejor lector de PDFs.** Si `vibe-pdf` era el mejor peor lector, este es el otro extremo.

Anacleto es un lector de PDF escrito desde cero en C11: analizador, intérprete y rasterizador
propios, sin MuPDF, PDFium ni PDFKit. **Sin GPU. Solo C.** Su único objetivo es la arena: abrir
los nueve monstruos, dibujarlos bien y ser el más rápido en cada prueba.

## Módulos

| Fichero | Qué resuelve |
|---|---|
| `src/pdf.c` | mmap, xref clásica y en stream, object streams, filtros (incl. CCITT G3/G4), predictores y cifrado |
| `src/cifrado.c` | cifrado estándar PDF (RC4 y AES-128/256, V1–V5 / R2–R6) |
| `src/arbol.c` | árbol de páginas iterativo con herencia, para 1 M de niveles |
| `src/contenido.c` | tokenizador e intérprete del contenido sobre un dispositivo abstracto |
| `src/dispositivo.c` | la vtable de dibujo: rasterizado, caché alfa de glifos, sombreados, patrones, imágenes, grupos |
| `src/raster.c` | caminos, rellenos y trazos con cobertura analítica y NEON |
| `src/sombra.c` | sombreados tipo 1–7 (incluidas mallas/parches con `/Function`) |
| `src/patron.c` | patrones de mosaico anidados, media recursiva y caché |
| `src/imagen.c` | imágenes en streaming, reducción por cajas |
| `src/inflar.c` | DEFLATE propio con decodificación paralela de un único stream |
| `src/jit.c` | compilador de funciones tipo 4 a ARM64 y x86-64 |
| `src/fuente.c` | TrueType, CFF (incl. `Encoding` nativo y `/gNNNN`), Type 1, CID, colecciones TTC, fuentes estándar, respaldo CJK y glifos |
| `src/cmap.c` | parser de CMap (1–4 bytes), `OneByteIdentityH`, CMaps CJK predefinidos y modo vertical `WMode` |
| `src/jbig2.c` | decodificador JBIG2 (ITU-T T.88) autónomo |
| `src/jpx.c` | decodificador JPEG 2000 (ISO/IEC 15444-1) autónomo |
| `src/trans.c` | grupos de transparencia, modos de fusión y máscaras suaves |
| `src/color.c` | espacios de color y conversión a RGB |
| `src/jpeg.c` | imágenes DCTDecode |
| `src/ppm.c` | escritura y lectura de PPM |
| `src/hilos.c` | pool de hilos, atómicos y franjas |
| `src/perfil.c` | contadores por fase con coste cero apagados |

## Compilar y usar

Desde la raíz del repositorio:

```sh
python3 medir/arena.py compilar
lectores/bin/anacleto out/singularidad_babel.pdf 1000 out/babel 2
```

El protocolo del adaptador es el de `medir/adaptadores/comun.h`.

## Pruebas

- Unitarias de los módulos: `sh medir/adaptadores/anacleto/pruebas/ejecutar.sh`
- Dibujo contra MuPDF en variantes pequeñas de los monstruos: `python3 medir/test_anacleto.py --generar`
  (en CI; genera los PDFs, no en local)

## Novedades en 0.9.0

- **Fuentes y sustitución (`fuente.h`, `fuente.c`)**: soporte de rutas `liberation2` y `urw-base35` antes de `DejaVu` en Linux (métricas exactas Helvetica/Times/Courier sin engrosamiento) y nuevas rutas CJK (`NotoSerifCJK`, `ipafont`, `takao`, `DroidSansFallback`); nueva API `fuente_estilo_sustituta()` con los bits de estilo reales de la cara cargada; recorte de tablas TrueType truncadas en `ttf_carga_tablas()` y tolerancia a `hmtx` ausente o corta en `ttf_prepara()`; `FontMatrix` afín 2×2 completa en Type 1 y CFF; supresión de cajas `.notdef` cuando hay fuente sustituta cargada; soporte de nombres `g<4 hex>` y `G<1..4 hex>` y renderizado explícito de CID 0 en `fuente_glifo_cid()`.
- **Anotaciones y transparencia (`anacleto.c`, `contenido.c`)**: evitar doble aplicación de `/CA` y aislamiento de `/BM` cuando `/AP /N` existe; ejecución aislada de `/AP` tras aplicar `/Rect`, `M` y `/BBox` en el dispositivo para tolerar `Q` desequilibrados; grupo de objeto con `opacidad_r` (`ca`) en imágenes no máscara (`/I1 Do` e inline `BI..ID..EI`) evitando doble opacidad.
- **Rendimiento (`contenido.c`)**: ruta rápida de enteros/decimales ajustada en `numero_rapido()`.

## Novedades en 0.8.0

- **Conformidad ISO y color**: soporte de espacios por defecto (`/DefaultGray`, `/DefaultRGB`, `/DefaultCMYK`) en paletas, tintas planas e imágenes entre páginas, imágenes en línea con espacios con nombre (`DeviceN`), imágenes y predictores PNG de hasta 32 tintas, `3 Tr` en fuentes Type 3, patrones en trazos de texto, anclaje de mosaicos heredados, prioridad de `/SMask` de imagen, recorte de `/BBox` giradas en sombreados, grupos knockout en bloques de texto `BT..ET`, guiones dinámicos sin recorte a 64 elementos y evaluación directa por píxel en sombreados tipo 1 sin lote.
- **Estabilidad y memoria**: tope anti-bomba de `768 MiB` en flujos Flate y `/Contents`, caché LRU de imágenes reducidas y caché de Forms puros anidados sin `/ExtGState`, deduplicación exacta de segmentos y uniones en trazos repetidos sin guiones, y grosor de trazo de `0 w` ajustado en texturas supermuestreadas.
- **Fuentes, CMap y corrientes**: CMaps Adobe CJK predefinidos con conversión inversa CID→Unicode y UTF-16BE, duplicación correcta de guiones impares y devanado negativo uniforme en trazos, escala de trazo de texto basada solo en CTM, y soporte de `/CA`, `/BM` y respaldo `/V` en apariencias `/Annots`.

## Novedades en 0.7.0

- **Conformidad ISO**: correcciones en `funcion_trece` (`color.c`), `axial_nulo` y `malla_relleno` (`sombra.c`), `jpeg_colortransform` (`jpeg.c`), `imagen_matte` y `smask_manda` (`imagen.c`, `puente_imagen.c`), `inline_ei` (`contenido.c`, `dispositivo.c`) y `knockout_anidado` (`trans.c`, `dispositivo.c`).
- **Páginas corrientes**: correcciones en `lejana` (`patron.c`), `ida` y guiones impares microscópicos (`dispositivo.c`), y `copias` con grupos knockout no aislados (`trans.c`, `dispositivo.c`).
- **Fuentes y texto (`fuente.c`, `contenido.c`, `dispositivo.c`)**: tablas compartidas de anchos AFM Standard-14 aplicadas en `TJ` cuando faltan `/Widths`, soporte de `/Differences` con respaldo `StandardEncoding` para Type 1/MMType1, y respaldo a `Encoding` nativo en Type 1/CFF sin codificación base.
- **Rendimiento y fidelidad**: pool de hilos compartido (`hilos.c`, `imagen.c`, `trans.c`), caché de texturas de Forms entre páginas (invalidada al cambiar de documento o rotación), texturas `sin_rotar` a 2× en potencia de dos con mipmap desde el primer dibujado y degradado transparente en el borde (sin desplazamiento con signo UB en punto fijo), `GLIFO_CACHE_SLOTS` ampliado a 4096 y conversión CMYK de 4 etapas (`color.h`).

## Límites conocidos

- Los perfiles ICC no se interpretan: se usa su `/Alternate` o el espacio que sugiere `/N`.
- Las mallas de parches tipo 4, 6 y 7 parten del soporte de los triángulos tipo 5.
- No hay firmas digitales.
- El texto de las fuentes estándar 14 se dibuja con una fuente del sistema o, si no hay, con cajas de tinta media.

## Créditos

Lo que no es original y su licencia: ver [CREDITOS.md](CREDITOS.md).

## Fardón

Esto es lo que dice [vgb95](https://github.com/vgb95) de Anacleto. Consulta la [tabla de resultados](https://pdf-arena.com/) para ver qué pasa realmente con el Winnie the Pooh y su lector.

> Un lector para domarlos a todos: desde la República Popular Xina hasta el fin del mundo.
> Sin GPU. Sin MuPDF. Sin PDFium. Solo C. Y aun así, por delante.
> Doce de doce, cada celda por delante del mejor. Get mogged, midwits.
