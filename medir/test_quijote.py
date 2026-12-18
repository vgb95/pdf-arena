"""Pruebas de Quijote. Antes: generar los nueve PDFs en out/ y `python3 medir/arena.py compilar`.

    python3 medir/test_quijote.py -v

Cubren: las respuestas correctas de medir/referencia.py, los monstruos reescritos con `mutool clean -s`,
parámetros de generar.py distintos de los de por defecto, páginas con contenido mezclado, comparaciones con
MuPDF en documentos de control, sesiones de varias páginas y casos límite, y lo que cambió en la versión 2 (la tubería de
Deflate, el compositor de cascadas, el código nativo y la xref en paralelo). QUIJOTE_TRAZA=1 hace que el lector
cuente por stderr qué ruta sigue cada página; varias pruebas lo usan para comprobar que no hay atajos ni caídas.
"""
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
import unittest
from unittest.mock import patch
import zlib

import numpy as np

import arena
import referencia
import generar
from generar import PDF

MUTOOL = Path(arena.primero('mupdf/mupdf-*-source') or '') / 'build/release/mutool'
LIMPIOS = Path(arena.PDFS_DIR) / 'clean'


def documento(ruta, contenidos, w=40, h=20, recursos='<< >>', extra='', objetos=()):
    """PDF de varias páginas, cada una con su contenido. `objetos`: cuerpos de objetos extra (3 0 R en adelante...)."""
    pdf = PDF(ruta)
    catalogo, raiz = pdf.ids(2)
    extras = [pdf.alloc() for _ in objetos]
    for num, cuerpo in zip(extras, objetos):
        if isinstance(cuerpo, tuple):
            pdf.small_stream(num, cuerpo[0], cuerpo[1])
        else:
            pdf.obj(num, cuerpo)
    hijos = []
    for i, datos in enumerate(contenidos):
        pagina, flujo = pdf.ids(2)
        hijos.append(f'{pagina} 0 R')
        if i % 2:
            pdf.stream(flujo, '', [datos])
        else:
            pdf.small_stream(flujo, '', datos)
        pdf.obj(pagina, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 {w} {h}] {extra} '
                        f'/Resources {recursos} /Contents {flujo} 0 R >>')
    pdf.obj(raiz, f'<< /Type /Pages /Kids [{" ".join(hijos)}] /Count {len(hijos)} >>')
    pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
    pdf.close(catalogo)
    return extras


class Quijote(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.ruta = self.dir / 'otro nombre.pdf'
        self.traza = ''

    def ejecutar(self, pdf, lado, paginas=(1,), motor='quijote', error=False, limite=120):
        exe = Path(arena.BIN) / motor
        if motor == 'quijote':
            exe = os.environ.get('QUIJOTE_BIN', exe)
        prefijo = self.dir / motor
        for n in paginas:
            Path(f'{prefijo}_p{n}.ppm').unlink(missing_ok=True)
        r = subprocess.run([exe, pdf, str(lado), prefijo, *map(str, paginas)], timeout=limite, capture_output=True,
                           text=True, env={**os.environ, 'QUIJOTE_TRAZA': '1'})
        if motor == 'quijote':
            self.traza = r.stderr
        self.assertEqual(r.returncode, int(error), r.stderr)
        eventos = [json.loads(l) for l in r.stdout.splitlines()]
        self.eventos = eventos
        self.assertEqual([e['paso'] for e in eventos], ['motor', 'abrir'] + ['pagina'] * len(paginas))
        self.assertEqual([e['n'] for e in eventos[2:]], list(paginas))
        imagenes = []
        for evento in eventos[2:]:
            ruta = f"{prefijo}_p{evento['n']}.ppm"
            if 'error' in evento:
                self.assertTrue(error)
                self.assertFalse(Path(ruta).exists())
                continue
            im = arena.leer_ppm(ruta)
            self.assertEqual(evento['px'], list(im.shape[1::-1]))
            imagenes.append(im.astype(np.int16))
        return imagenes

    def limpiar(self, origen, destino):
        """Reescribe los streams de contenido con `mutool clean -s`, como en out/clean."""
        r = subprocess.run([MUTOOL, 'clean', '-s', origen, destino], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def sin_mupdf_puro(self):
        self.assertNotIn('fichero original', self.traza)

    def vectorial(self):
        self.assertIn('ruta vectorial:', self.traza)

    def igual_que_mupdf(self, pdf, lado, paginas=(1,)):
        ims = self.ejecutar(pdf, lado, paginas)
        controles = self.ejecutar(pdf, lado, paginas, motor='mupdf')
        for im, control in zip(ims, controles):
            np.testing.assert_equal(im, control)
        return ims


# ----------------------------------------------------------------------------------------- referencias

class Referencias(Quijote):
    """Los cuatro monstruos con respuesta calculable, tal como salen de generar.py y tras `mutool clean -s`."""

    def comparar(self, pdf, pagina, esperado):
        im, = self.ejecutar(pdf, referencia.N, (pagina,))
        esperado = (np.clip(esperado, 0, 1) * 255 + .5).astype(np.int16)
        self.assertEqual(im.shape, esperado.shape)
        self.sin_mupdf_puro()
        return abs(im - esperado)

    def variantes(self, nombre):
        yield Path(arena.PDFS_DIR) / f'singularidad_{nombre}.pdf'
        limpio = LIMPIOS / f'singularidad_{nombre}.pdf'
        if limpio.exists():
            yield limpio

    def test_babel(self):
        for pdf in self.variantes('babel'):
            for pagina, zoom in ((1, False), (2, True)):
                esperado = referencia.ref_babel(zoom)
                if zoom and pdf.parent == LIMPIOS:
                    # `mutool clean` estropea la matriz de la ampliación: su lector de números desborda con
                    # 6e19 y escribe 997195776. El fichero reescrito pide otra ampliación, y esa es la que
                    # hay que dibujar: se calcula su respuesta con las mismas funciones de la referencia.
                    escala = int(re.search(rb'/Matrix\s*\[\s*(\d{7,})\s', pdf.read_bytes()).group(1))
                    self.assertNotEqual(escala, 6 * 10 ** 19)
                    esperado = self.babel_ampliada(escala)
                error = self.comparar(pdf, pagina, esperado)
                self.assertLess(error.mean(), .01, pdf)
                self.assertLess((error > 1).mean(), 5e-4 if pdf.parent == LIMPIOS else 1e-4, pdf)

    @staticmethod
    def babel_ampliada(escala):
        """Página de babel con el patrón de nivel 0 ampliado `escala` veces sobre el origen."""
        medias = referencia.babel_medias()
        total, S = np.zeros((referencia.N, referencia.N, 3)), 4
        for i in range(S):
            for j in range(S):
                x, y = referencia.centros(600, (i + 0.5) / S, (j + 0.5) / S)
                total += referencia.babel(x / escala, y / escala, 600 / referencia.N / escala, 0, medias)
        return total / S ** 2

    def test_oraculo(self):
        esperado = referencia.ref_oraculo()
        for pdf in self.variantes('oraculo'):
            error = self.comparar(pdf, 1, esperado)
            # `clean` reescribe el dominio en precisión simple (-2.0999999): en el borde del conjunto, que es
            # caótico, eso mueve algunos píxeles. En el original quedan dos píxeles de cada diez mil, y son de
            # la referencia (ver la prueba siguiente).
            limpio = pdf.parent == LIMPIOS
            self.assertLess(error.mean(), .2 if limpio else .05, pdf)
            self.assertLess((error > 1).mean(), .004 if limpio else .0005, pdf)
            self.assertIn('bloque reenrollado', self.traza)

    def test_oraculo_operador_a_operador(self):
        # La función del PDF, operador a operador y en doble precisión con numpy: `dup mul exch dup mul exch
        # sub` son dos productos y una resta, cada uno con su redondeo. Tiene que salir idéntico, sin un píxel
        # de diferencia. referencia.py calcula lo mismo como `z * z + c` con complejos, y NumPy en ARM64
        # fusiona ahí producto y suma (un redondeo menos): por eso difiere en unos 200 píxeles del borde.
        x0, x1, y0, y1 = generar.ORACULO_DOM
        x, y = referencia.centros(x1 - x0)
        cx, cy = (x + (x0 + x1) / 2).ravel(), (y + (y0 + y1) / 2).ravel()
        zx, zy, n, idx = np.zeros_like(cx), np.zeros_like(cx), np.zeros(cx.size), np.arange(cx.size)
        for _ in range(referencia.ITERACIONES):
            vivos = zy * zy + zx * zx < 4       # 2 copy dup mul exch dup mul add 4 lt
            zx, zy, cx, cy, idx = zx[vivos], zy[vivos], cx[vivos], cy[vivos], idx[vivos]
            im = zx * zy * 2                    # 2 copy mul 2 mul
            re = zx * zx - zy * zy              # 3 1 roll dup mul exch dup mul exch sub
            zx, zy = re + cx, im + cy           # 4 index add exch 3 index add
            n[idx] += 1                         # 3 -1 roll 1 add 3 1 roll
        q = np.sqrt(n) * 40
        esperado = np.stack([(np.sin(np.radians(q + d)) + 1) / 2 for d in (0, 50, 110)], 1)
        esperado[n >= referencia.ITERACIONES] = 0
        error = self.comparar(Path(arena.PDFS_DIR) / 'singularidad_oraculo.pdf', 1,
                              esperado.reshape(referencia.N, referencia.N, 3))
        self.assertEqual(error.max(), 0)

    def test_guiones(self):
        # El PDF redondea las coordenadas de las franjas (y `clean -s` aún más); la referencia usa las ideales.
        esperado = referencia.ref_guiones()
        for pdf in self.variantes('guiones'):
            error = self.comparar(pdf, 1, esperado)
            self.assertLess(error.mean(), .001, pdf)
            self.assertLess((error > 1).mean(), 1e-4, pdf)
            self.vectorial()

    def test_ovillo(self):
        # La referencia muestrea 2500 puntos por aguja; el lector integra entre bordes de píxel.
        esperado = referencia.ref_ovillo()
        for pdf in self.variantes('ovillo'):
            error = self.comparar(pdf, 1, esperado)
            self.assertLess(error.mean(), 1, pdf)
            self.assertLess(np.percentile(error, 99), 10, pdf)
            self.assertLess(error.max(), 40, pdf)
            self.vectorial()


# ----------------------------------------------------------------------------------------- reescritos

class Reescritos(Quijote):
    """`mutool clean -s` cambia el formato de todo (espacios, números, q/Q añadidos) pero no lo que se dibuja."""

    def test_fractal_y_malla(self):
        for nombre, tolerancia in (('fractal', 1.5), ('malla', .5)):
            limpio = LIMPIOS / f'singularidad_{nombre}.pdf'
            if not limpio.exists():
                self.skipTest('falta out/clean')
            a, = self.ejecutar(Path(arena.PDFS_DIR) / f'singularidad_{nombre}.pdf', 600)
            b, = self.ejecutar(limpio, 600)
            self.sin_mupdf_puro()
            self.assertLess(abs(a - b).mean(), tolerancia, nombre)
            self.assertGreater(b.std(), 10)

    def test_abismo(self):
        generar.gen_abismo(self.ruta, niveles=7, profundo=12)
        limpio = self.dir / 'limpio.pdf'
        self.limpiar(self.ruta, limpio)
        a, = self.ejecutar(self.ruta, 500)
        self.vectorial()
        b, = self.ejecutar(limpio, 500)
        self.vectorial()
        # `clean` redondea las coordenadas a precisión simple: no son idénticos, pero casi.
        self.assertLess(abs(a - b).mean(), .2)
        self.assertLess(a.mean(), 250)

    def test_abismo_autentico(self):
        # El de verdad: reescrito son 335 MB de contenido sin comprimir, que se leen en una veintena de lotes.
        limpio = LIMPIOS / 'singularidad_abismo.pdf'
        if not limpio.exists():
            self.skipTest('falta out/clean/singularidad_abismo.pdf')
        a, = self.ejecutar(Path(arena.PDFS_DIR) / 'singularidad_abismo.pdf', 1000)
        self.vectorial()
        b, = self.ejecutar(limpio, 1000)
        self.vectorial()
        self.assertNotIn('descartada', self.traza)
        self.assertLess(abs(a - b).mean(), .01)
        self.assertLessEqual(abs(a - b).max(), 2)

    def test_infinito(self):
        generar.gen_infinito(self.ruta, paginas=300, objstm=40, seed=5, fractal_pagina=1)
        limpio = self.dir / 'limpio.pdf'
        self.limpiar(self.ruta, limpio)
        for pagina in (1, 150, 300):
            self.igual_que_mupdf(limpio, 300, (pagina,))

    def test_gigapixel(self):
        # Un stream de imagen no es contenido, pero el fichero entero se reescribe: otros números de objeto.
        lado = 4200
        generar.gen_gigapixel(self.ruta, lado=lado)
        limpio = self.dir / 'limpio.pdf'
        self.limpiar(self.ruta, limpio)
        a, = self.ejecutar(self.ruta, 120)
        self.assertIn('reducida', self.traza)
        b, = self.ejecutar(limpio, 120)
        self.assertIn('reducida', self.traza)
        np.testing.assert_equal(a, b)


# ----------------------------------------------------------------------------------------- otros parámetros

class OtrosParametros(Quijote):
    def test_oraculo(self):
        for iteraciones, lado in ((13, 101), (300, 257)):
            with patch.multiple(referencia, N=lado, ITERACIONES=iteraciones):
                generar.gen_oraculo(self.ruta, iteraciones=iteraciones)
                im, = self.ejecutar(self.ruta, lado)
                esperado = (referencia.ref_oraculo() * 255 + .5).astype(np.int16)
                self.assertLess(abs(esperado - im).mean(), .1, iteraciones)

    def test_babel(self):
        for pisos, lado in ((1, 101), (2, 333), (5, 200), (9, 640)):
            with patch.multiple(referencia, N=lado, PISOS=pisos):
                generar.gen_babel(self.ruta, pisos=pisos)
                portada, zoom = self.ejecutar(self.ruta, lado, (1, 2))
                esperado = (referencia.ref_babel(False) * 255 + .5).astype(np.int16)
                self.assertLess(abs(esperado - portada).mean(), .01, pisos)
                # Con menos pisos que el zoom, la ampliación cae entera en el fondo blanco del último nivel.
                np.testing.assert_equal(zoom, np.full_like(zoom, 255))

    def test_guiones(self):
        # Otras direcciones y colores, más franjas, otra resolución y otro periodo.
        capas = [(0, "0.5 0 0.3"), (53, "0.05 0.3 1"), (127, "0.9 0.6 0.4")]
        with patch.object(generar, 'GUIONES_FAMILIAS', capas), patch.multiple(referencia, N=857, LINEAS=801):
            generar.gen_guiones(self.ruta, lineas=referencia.LINEAS, periodo=7e-6)
            im, = self.ejecutar(self.ruta, referencia.N)
            self.vectorial()
            esperado = (referencia.ref_guiones() * 255 + .5).astype(np.int16)
            self.assertLess(abs(esperado - im).mean(), .002)

    def test_guiones_visibles(self):
        # Con guiones de varios píxeles no hay nada que promediar: tienen que verse, como en MuPDF.
        generar.gen_guiones(self.ruta, lineas=30, periodo=600)
        self.igual_que_mupdf(self.ruta, 300)

    def test_ovillo(self):
        with patch.multiple(referencia, N=400, AGUJAS=20_000):
            generar.gen_ovillo(self.ruta, agujas=referencia.AGUJAS)
            im, = self.ejecutar(self.ruta, referencia.N)
            self.vectorial()
            esperado = (referencia.ref_ovillo() * 255 + .5).astype(np.int16)
            error = abs(esperado - im)
            self.assertLess(error.mean(), 1)
            self.assertLess(np.percentile(error, 99), 12)

    def test_gigapixel(self):
        # El control calcula la media de cada caja directamente de la fuente, sin leer píxeles de ningún visor.
        n, lado = 4099, 97
        generar.gen_gigapixel(self.ruta, lado=n)
        rgb = np.frombuffer(b''.join(generar.gigapixel_chunks(n)), np.uint8).reshape(n, n, 3)
        im, = self.ejecutar(self.ruta, lado)
        self.assertIn('reducida', self.traza)
        bordes = np.rint(np.arange(lado + 1) * n / lado).astype(int)
        for j, (y, fin_y) in enumerate(zip(bordes, bordes[1:])):
            for i, (x, fin_x) in enumerate(zip(bordes, bordes[1:])):
                media = rgb[y:fin_y, x:fin_x].mean((0, 1))
                self.assertLessEqual(abs(im[j, i] - media).max(), .50001)

    def test_malla(self):
        # Pequeña: la dibuja MuPDF y sale idéntica.
        generar.gen_malla(self.ruta, rejilla=97)
        self.igual_que_mupdf(self.ruta, 461)
        # Con más triángulos que píxeles entra el rasterizador propio (muestreo, sin suavizado de MuPDF).
        generar.gen_malla(self.ruta, rejilla=420)
        im, = self.ejecutar(self.ruta, 300)
        self.assertIn('sombreado', self.traza)
        control, = self.ejecutar(self.ruta, 300, motor='mupdf')
        self.assertLess(abs(im - control).mean(), 8)
        self.assertGreater(np.corrcoef(im.ravel(), control.ravel())[0, 1], .9)
        self.assertGreater(im.std(), 35)

    def test_fractal(self):
        # Profundidad tres: no hay cascada que guardar. MuPDF despliega los formularios y sale idéntico.
        generar.gen_fractal(self.ruta, profundidad=3, curvas=50)
        self.igual_que_mupdf(self.ruta, 500)
        # Profundidad cuatro: ya hay cascada y se dibuja con texturas por nivel. El control es MuPDF a ocho
        # veces la resolución, promediado; a la resolución pedida MuPDF engorda los trazos finos y oscurece.
        generar.gen_fractal(self.ruta, profundidad=4, curvas=12)
        im, = self.ejecutar(self.ruta, 320)
        self.assertIn('en cascada', self.traza)
        fino, = self.ejecutar(self.ruta, 2560, motor='mupdf')
        verdad = fino.reshape(320, 8, 320, 8, 3).mean((1, 3))
        directo, = self.ejecutar(self.ruta, 320, motor='mupdf')
        self.assertLess(abs(im - verdad).mean(), 9)
        self.assertLess(abs(im - verdad).mean(), abs(directo - verdad).mean())
        self.assertLess(abs(im.mean((0, 1)) - verdad.mean((0, 1))).max(), 3)
        self.assertGreater(np.corrcoef(im.ravel(), verdad.ravel())[0, 1], .9)

    def test_infinito(self):
        # Otras ubicaciones de objetos, tamaños, rotaciones y sin marcadores.
        generar.gen_infinito(self.ruta, paginas=503, objstm=61, seed=37, fractal_pagina=0, marcadores=False)
        self.igual_que_mupdf(self.ruta, 412, (503, 271, 1, 502))
        self.assertEqual(self.eventos[1]['paginas'], 503)
        # Bastante hondo como para indexar el árbol entero.
        generar.gen_infinito(self.ruta, paginas=5000, objstm=300, seed=11, fractal_pagina=0)
        ims = self.ejecutar(self.ruta, 200, (5000, 4321, 2))
        self.assertIn('índice del árbol', self.traza)
        controles = self.ejecutar(self.ruta, 200, (5000, 4321, 2), motor='mupdf', limite=300)
        for im, control in zip(ims, controles):
            np.testing.assert_equal(im, control)

    def test_abismo(self):
        # Tres niveles: contenido corriente, idéntico a MuPDF.
        generar.gen_abismo(self.ruta, niveles=3, profundo=8)
        self.igual_que_mupdf(self.ruta, 412)
        # Siete: miles de marcos y rótulos por debajo del píxel. MuPDF los engorda y oscurece; el control es el
        # propio MuPDF a 32 veces la resolución (donde ya no engorda nada), promediado.
        generar.gen_abismo(self.ruta, niveles=7, profundo=12)
        im, = self.ejecutar(self.ruta, 250)
        self.vectorial()
        fino, = self.ejecutar(self.ruta, 8000, motor='mupdf')
        verdad = fino.reshape(250, 32, 250, 32, 3).mean((1, 3))
        directo, = self.ejecutar(self.ruta, 250, motor='mupdf')
        self.assertLess(abs(im - verdad).mean(), 6)
        self.assertLess(abs(im - verdad).mean(), abs(directo - verdad).mean())
        self.assertLess(abs(im.mean((0, 1)) - verdad.mean((0, 1))).max(), 4)


# ----------------------------------------------------------------------------------------- contenido mezclado

FUENTE = '<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>'
IMAGEN = ('/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceRGB /BitsPerComponent 8',
          bytes([255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 0]))


class Mezclado(Quijote):
    def test_todo_vectorial(self):
        # Trama fina + texto grande + curvas + relleno: todo lo sabe pintar la ruta vectorial, en orden.
        trama = 'q 1 0 0 RG 40 w [.0003 .0009] 0 d 0 50 m 200 50 l S Q'
        resto = ('0 0 1 rg 20 120 60 40 re f 0 .5 0 rg 120 150 m 150 190 190 190 180 130 c h f '
                 '0 0 0 rg BT /F1 24 Tf 10 82 Td (Quijote) Tj ET')
        fuente, = documento(self.ruta, [trama + ' ' + resto, resto], 200, 200, '<< /Font << /F1 3 0 R >> >>',
                            objetos=[FUENTE])
        mixta, solo = self.ejecutar(self.ruta, 400, (1, 2))
        self.vectorial()
        control, = self.ejecutar(self.ruta, 400, (2,), motor='mupdf')
        # La franja: un cuarto de tinta roja sobre blanco, sin bordes suavizados.
        np.testing.assert_equal(mixta[260:340, 10:390], np.full((80, 380, 3), [255, 191, 191]))
        # Lo demás es lo mismo que sin trama, y eso lo dibuja MuPDF (la página 2 no tiene nada raro).
        np.testing.assert_equal(solo, control)
        fuera = np.ones((400, 400), bool)
        fuera[255:345] = False
        self.assertLess(abs(mixta - control)[fuera].mean(), .6)
        self.assertLess(np.percentile(abs(mixta - control)[fuera], 99.5), 40)

    def test_con_lo_que_no_sabe(self):
        # Una imagen y un modo de mezcla sacan la página de la ruta vectorial. MuPDF se queda con todo, pero el
        # trazo de guiones invisibles le llega ya convertido en su tono medio: sin eso no terminaría.
        trama = 'q 0 0 1 RG 40 w [.0003 .0009] 0 d 0 50 m 200 50 l S Q'
        resto = 'q 60 0 0 60 20 120 cm /Im Do Q /G gs 1 0 0 rg 100 110 80 80 re f'
        documento(self.ruta, [trama + ' ' + resto, resto], 200, 200,
                  '<< /XObject << /Im 3 0 R >> /ExtGState << /G << /BM /Multiply >> >> >>', objetos=[IMAGEN])
        t = time.time()
        mixta, solo = self.ejecutar(self.ruta, 400, (1, 2))
        self.assertLess(time.time() - t, 5)
        self.assertIn('ruta vectorial descartada', self.traza)
        self.sin_mupdf_puro()
        control, = self.ejecutar(self.ruta, 400, (2,), motor='mupdf')
        np.testing.assert_equal(solo, control)
        np.testing.assert_equal(mixta[:240], control[:240])
        # (MuPDF cuantiza la opacidad a 8 bits: de ahí el margen.)
        np.testing.assert_allclose(mixta[270:330, 10:390], np.broadcast_to([191, 191, 255], (60, 380, 3)), atol=3)

    def test_guiones_con_fase_y_remates(self):
        # La fase no cambia el tono. Los remates salientes alargan cada guion medio ancho por cada lado.
        base = 'q 0 0 0 RG 10 w {} [.001 .003] {} d 0 10 m 40 10 l S Q'
        documento(self.ruta, [base.format('0 J', 0), base.format('0 J', '.0015'), base.format('2 J', 0)])
        a, b, c = self.ejecutar(self.ruta, 80, (1, 2, 3))
        np.testing.assert_allclose(a[12:28], np.full((16, 80, 3), 191), atol=1)
        np.testing.assert_equal(a, b)
        np.testing.assert_equal(a[:9], 255)
        # Con remate cuadrado y 10 de ancho, los guiones se funden: trazo macizo.
        np.testing.assert_equal(c[12:28, 12:68], 0)

    def test_patrones_a_mano(self):
        # Dos niveles de mosaico que no se parecen a babel: celdas con hueco (el paso es mayor que la caja),
        # triángulos, un trazo, matrices con escala y traslación, y un paso interior que no divide al exterior.
        dentro = ('/PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] /XStep 12 /YStep 12 '
                  '/Matrix [.5 0 0 .5 0 0] /Resources << >>', '1 0 0 rg 1 1 m 9 2 l 4 9 l h f 0 0 1 rg 6 6 4 4 re f')
        fuera = ('/PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 50 50] /XStep 50 /YStep 50 '
                 '/Matrix [1 0 0 1 3 7] /Resources << /Pattern << /Q 3 0 R >> >>',
                 '/Pattern cs /Q scn 0 0 50 50 re f 0 .6 0 rg 10 10 m 40 15 l 25 40 l h f '
                 '0 0 0 RG 2 w 5 45 m 45 45 l S')

        def triangulo(x, y, pts):
            lados = [(bx - ax) * (y - ay) - (by - ay) * (x - ax) for (ax, ay), (bx, by) in zip(pts, pts[1:] + pts[:1])]
            return (lados[0] > 0) & (lados[1] > 0) & (lados[2] > 0)

        def correcto(lado_pt, px):
            # La respuesta, punto a punto con numpy: 4 x 4 muestras por píxel. La celda exterior se pinta una
            # vez y se repite; el mosaico interior va anclado a ella (8.7.3.1: la celda «se replica»).
            c = (np.arange(4 * px) + .5) / (4 * px) * lado_pt
            x, y = np.meshgrid(c, lado_pt - c)
            u, v = (x - 3) % 50, (y - 7) % 50
            qx, qy = (2 * u) % 12, (2 * v) % 12
            rgb = np.ones((4 * px, 4 * px, 3))
            rgb[triangulo(qx, qy, [(1, 1), (9, 2), (4, 9)]) & (qx < 10) & (qy < 10)] = (1, 0, 0)
            rgb[(qx >= 6) & (qx < 10) & (qy >= 6) & (qy < 10)] = (0, 0, 1)
            rgb[triangulo(u, v, [(10, 10), (40, 15), (25, 40)])] = (0, .6, 0)
            rgb[(u >= 5) & (u < 45) & (v >= 44) & (v < 46)] = 0
            return np.rint(rgb.reshape(px, 4, px, 4, 3).mean(axis=(1, 3)) * 255)

        for lado_pt in 200, 5:
            documento(self.ruta, [f'/Pattern cs /P scn 0 0 {lado_pt} {lado_pt} re f'], lado_pt, lado_pt,
                      '<< /Pattern << /P 4 0 R >> >>', objetos=[dentro, fuera])
            im, = self.ejecutar(self.ruta, 800)
            self.assertIn('patrón:', self.traza)
            dif = abs(im - correcto(lado_pt, 800))
            self.assertLess(dif.mean(), .02, lado_pt)
            self.assertLess((dif.max(axis=2) > 1).mean(), .001, lado_pt)
            if lado_pt == 200:
                # Con las celdas a la vista y en píxeles enteros MuPDF las dibuja igual, salvo el suavizado
                # de los bordes. (Ampliado no sirve de control: cuando no llega a repetir la celda la ejecuta
                # baldosa a baldosa con el mosaico interior anclado a la página, y le sale otro dibujo.)
                control, = self.ejecutar(self.ruta, 800, motor='mupdf')
                self.assertGreater(control.std(), 60)
                self.assertLess(abs(im - control).mean(), 1.2)
                self.assertLess((abs(im - control).max(axis=2) > 48).mean(), .004)

    def test_rectangulos_de_patron(self):
        # El mismo dibujo con re, con líneas en otro orden y con cierres explícitos o implícitos.
        # Probar tanto el área media de la celda subpíxel como el contorno visible.
        dic = '/PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] /XStep 10 /YStep 10 /Resources << >>'
        dibujos = [
            '0 0 7 10 re f 1 1 8 8 re S',
            '7 10 m 7 0 l 0 0 l 0 10 l f 9 9 m 1 9 l 1 1 l 9 1 l h S',
            '0 10 m 0 0 l 7 0 l 7 10 l h f 1 1 m 1 9 l 9 9 l 9 1 l s',
        ]
        for lado in (8, 200):
            for i, dibujo in enumerate(dibujos):
                fondo = '0 0 100 100 re' if not i else '100 100 m 0 100 l 0 0 l 100 0 l h'
                documento(self.ruta, [f'/Pattern cs /P scn {fondo} f'], 100, 100,
                          '<< /Pattern << /P 3 0 R >> >>',
                          objetos=[(dic, '1 0 0 rg 0 0 1 RG 1 w ' + dibujo)])
                im, = self.ejecutar(self.ruta, lado)
                self.vectorial()
                if not i:
                    control = im
                else:
                    np.testing.assert_equal(im, control)

    def test_condicionales_equivalentes(self):
        # El último bloque cambia de incremento. Debe ejecutarse aparte, no como otra vuelta.
        pasos = [
            'dup .75 lt { .03125 add } if',
            '0 index .75 exch gt { .03125 exch add } if',
            '1 copy .75 lt { .03125 add } if',
            'dup .75 exch gt { .03125 add } if',
            '1 copy .75 exch gt { .03125 exch add } if',
            '0 index .75 lt { .03125 exch add } if',
        ]
        funcion = '{ pop ' + ' '.join(pasos) + ' dup .75 lt { .125 add } if dup dup }'
        documento(self.ruta, ['/Sh sh'], 64, 64, '<< /Shading << /Sh 3 0 R >> >>', objetos=[
            '<< /ShadingType 1 /ColorSpace /DeviceRGB /Matrix [64 0 0 64 0 0] /Function 4 0 R >>',
            ('/FunctionType 4 /Domain [0 1 0 1] /Range [0 1 0 1 0 1]', funcion)])
        im, = self.ejecutar(self.ruta, 64)
        self.assertIn('con bloque reenrollado', self.traza)
        for i in range(64):
            x = (i + .5) / 64
            for paso in [.03125] * len(pasos) + [.125]:
                if x < .75:
                    x += paso
            np.testing.assert_equal(im[:, i], int(255 * x + .5))

    def test_funciones_a_mano(self):
        # Funciones PostScript que no son un Mandelbrot, contra la misma cuenta hecha con numpy en doble
        # precisión: pila (copy, roll, index, exch), condicionales, trigonometría, y un texto que se repite
        # cien veces salvo una, que es justo lo que el compilador reenrolla y lee sin volver a analizar.
        relleno = ' '.join(f'{k} {k} div mul' for k in range(2, 42))  # 80 operadores que no cambian nada
        vuelta, rara = '1.005 mul 0.0005 add ', '1.004 mul 0.0005 add '
        funciones = [
            f'{{ {relleno} 2 copy mul 3 1 roll add 2 div exch 1 index 0.5003 gt {{ pop 0.25 }} {{ 0.75 mul }} ifelse '
            '2 copy add 2 div }',
            '{ pop ' + vuelta * 40 + rara + vuelta * 59 + 'dup dup 0.5 mul exch sqrt exch }',
            f'{{ {relleno} 360 mul sin 2 div 0.5 add exch 180 mul cos abs 2 copy lt {{ exch }} if 2 copy sub }}',
        ]
        px = 200
        u = np.broadcast_to((np.arange(px) + .5) / px, (px, px))
        v = 1 - u.T
        s = (u + v) / 2
        b = np.where(s > .5003, .25, .75 * u * v)
        t = u.copy()
        for k in range(100):
            t = t * (1.004 if k == 40 else 1.005) + .0005
        a, c = np.sin(2 * np.pi * v) / 2 + .5, abs(np.cos(np.pi * u))
        esperado = [(s, b, (s + b) / 2), (t, np.sqrt(t), t / 2), (np.maximum(a, c), np.minimum(a, c), abs(a - c))]
        for texto, salidas in zip(funciones, esperado):
            documento(self.ruta, ['/Sh sh'], 100, 100, '<< /Shading << /Sh 3 0 R >> >>', objetos=[
                '<< /ShadingType 1 /ColorSpace /DeviceRGB /Domain [0 1 0 1] /Matrix [100 0 0 100 0 0] /Function 4 0 R >>',
                ('/FunctionType 4 /Domain [0 1 0 1] /Range [0 1 0 1 0 1]', texto)])
            im, = self.ejecutar(self.ruta, px)
            self.assertIn('sombreado de función', self.traza)
            bien = np.floor(np.clip(np.dstack(salidas), 0, 1) * 255 + .5)
            self.assertLessEqual(abs(im - bien).max(), 1, texto[:40])
            self.assertLess((im != bien).mean(), .002, texto[:40])
            self.assertEqual('reenrollado' in self.traza, texto.startswith('{ pop'), self.traza)

    def test_control_identico(self):
        # Páginas corrientes: ni un píxel de diferencia con MuPDF.
        pagina = ('q 0.2 0.4 0.9 rg 5 5 30 10 re f Q 1 0 0 RG 0.7 w 2 2 m 38 18 l S '
                  '0 0 0 rg BT /F1 6 Tf 4 8 Td (Hola, mundo) Tj ET q 1 0 0 1 20 10 cm 0 1 0 rg 0 0 5 0 360 arc Q')
        documento(self.ruta, [pagina.replace(' 0 0 5 0 360 arc', ' -5 -5 10 10 re f'),
                              '0.5 g 0 0 40 20 re f* [2 1] 0 d 0 0 1 RG 3 3 34 14 re S',
                              '/P cs 5 5 m 35 5 l 20 18 l h B'], 40, 20, '<< /Font << /F1 3 0 R >> >>', objetos=[FUENTE])
        self.igual_que_mupdf(self.ruta, 240, (1, 2, 3))
        self.sin_mupdf_puro()


# ----------------------------------------------------------------------------------------- páginas y casos límite

class Limites(Quijote):
    def test_vuelta_y_expulsion(self):
        # Cambiar de página, volver, expulsar la menos reciente y volver a pedirla.
        colores = np.eye(3, dtype=int)
        documento(self.ruta, [f'{r} {g} {b} rg 0 0 40 20 re f' for r, g, b in colores])
        paginas = (1, 2, 1, 3, 2, 2, 1)
        for n, im in zip(paginas, self.ejecutar(self.ruta, 80, paginas)):
            np.testing.assert_equal(im, np.full((40, 80, 3), 255 * colores[n - 1]))

    def test_pagina_inexistente(self):
        documento(self.ruta, ['1 0 0 rg 0 0 40 20 re f'])
        im, = self.ejecutar(self.ruta, 80, (2, 1, 99), error=True)
        np.testing.assert_equal(im, np.full((20 * 2, 80, 3), [255, 0, 0]))
        self.assertIn('error', self.eventos[2])
        self.assertIn('error', self.eventos[4])

    def test_protocolo(self):
        documento(self.ruta, ['1 0 0 rg 0 0 40 20 re f'] * 3)
        self.ejecutar(self.ruta, 80, (3,))
        self.assertEqual(self.eventos[0]['nombre'], 'Quijote')
        self.assertEqual(self.eventos[1]['paginas'], 3)
        self.assertEqual(self.eventos[2]['pt'], [40, 20])
        self.assertEqual(self.eventos[2]['px'], [80, 40])

    def test_giros_unidad_y_recorte(self):
        contenido = '1 0 0 rg 0 0 20 10 re f 0 0 1 rg 20 10 20 10 re f 0 g 3 3 m 37 17 l 2 w S'
        for extra in ('/Rotate 90', '/Rotate 180', '/Rotate 270', '/UserUnit 3', '/CropBox [5 2 30 17]',
                      '/Rotate 90 /CropBox [5 2 30 17] /UserUnit 2.5', '/Rotate -90'):
            documento(self.ruta, [contenido], extra=extra)
            self.igual_que_mupdf(self.ruta, 173)

    def test_plano_cobertura(self):
        # Con UserUnit, una línea de 1/8 de píxel centrada en una frontera aporta 1/16 a cada uno de los dos
        # píxeles: nada de engordarla a un píxel entero.
        marcos = ''.join(f'{100 + i} {100 + i} {600 - 2 * i} {600 - 2 * i} re\n' for i in range(0, 590, 8))
        pdf = PDF(self.ruta)
        catalogo, raiz, pagina, flujo, fuente = pdf.ids(5)
        pdf.obj(fuente, FUENTE)
        pdf.stream(flujo, '', ['1 J 1 j 1 1 1 rg 0 0 800 800 re f\n1 w 0 0 0 RG\n80 80 640 640 re\nS\n'
                               # Relleno para que la página sea de las que pide la ruta vectorial.
                               '1 1 1 RG 0.01 w\n' + marcos * 20 + 'S\n'])
        pdf.obj(pagina, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 800 800] /UserUnit 500 '
                        f'/Resources << /Font << /F1 {fuente} 0 R >> >> /Contents {flujo} 0 R >>')
        pdf.obj(raiz, f'<< /Type /Pages /Kids [{pagina} 0 R] /Count 1 >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)
        im, = self.ejecutar(self.ruta, 100)
        self.vectorial()
        np.testing.assert_equal(im[50, 8:12, 0], [255, 239, 239, 255])

    def test_agujas(self):
        # Mil agujas horizontales casi superpuestas: cada píxel pierde blanco como exp(-área).
        lineas = ['0 1 0 rg']
        for i in range(1024):
            y = 2.05 + i * .0008
            lineas.append(f'1 {y:.4f} m 9 {y + .0003:.4f} l 1 {y + .0006:.4f} l h')
        documento(self.ruta, ['\n'.join(lineas) + '\nf'], 10, 5)
        im, = self.ejecutar(self.ruta, 10)
        self.vectorial()
        esperado = np.full((5, 10, 3), 255.)
        blanco = 255 * np.exp(-1024 * .0006 * (1 - (np.arange(8) + .5) / 8))
        esperado[2, 1:9, 0] = esperado[2, 1:9, 2] = blanco
        np.testing.assert_allclose(im, esperado, atol=1.2)

    def test_fronteras_de_lote(self):
        # Un contenido grande se lee por lotes de tramos, y las fronteras caen donde caen: en mitad de un
        # número, de `rg`, de `f*`... Con tramos diminutos (QUIJOTE_TROZO) y el mismo contenido desplazado de
        # byte en byte, todas las posiciones de corte ocurren; ninguna puede cambiar el dibujo ni hacer
        # abandonar la ruta. (Con `mutool clean -s`, el abismo auténtico partía un `Tj` entre dos lotes.)
        unidad = '0 0 1 rg 5 5 30 10 re f* '
        paginas = [' ' * k + unidad * (1100000 // len(unidad)) + ('0 1 0 rg 0 0 5 5 re f' if k % 2 else '')
                   for k in range(len(unidad))]
        # (`documento` comprime las páginas pares; aquí interesan las otras, que van tal cual.)
        documento(self.ruta, [p for pagina in paginas for p in (pagina, 'q Q')])
        esperado = np.full((40, 80, 3), 255)
        esperado[10:30, 10:70] = [0, 0, 255]
        verde = esperado.copy()
        verde[30:, :10] = [0, 255, 0]  # el último operador, sin nada detrás, también cuenta
        with patch.dict(os.environ, {'QUIJOTE_TROZO': '1024'}):
            ims = self.ejecutar(self.ruta, 80, range(1, 2 * len(paginas), 2))
        self.assertEqual(self.traza.count('ruta vectorial:'), len(paginas), self.traza[-400:])
        self.assertNotIn('descartada', self.traza)
        for k, im in enumerate(ims):
            np.testing.assert_equal(im, verde if k % 2 else esperado, f'desplazamiento {k}')

    def test_lotes_con_varios_streams(self):
        # Ninguna parte llega a 1 MiB por sí sola. El color y el camino cruzan los
        # límites de stream, y hasta las coordenadas de una línea quedan partidas.
        pdf = PDF(self.ruta)
        catalogo, raiz, pagina, a, b, c = pdf.ids(6)
        pdf.small_stream(a, '', ' ' * (1 << 19) + 'q 0 0 1 rg 5 5 m 35')
        pdf.stream(b, '', [' 5 l 35 15 l 5 15 l h'])
        pdf.small_stream(c, '', ' f Q' + ' ' * (1 << 19))
        pdf.obj(pagina, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 40 20] '
                        f'/Resources << >> /Contents [{a} 0 R {b} 0 R {c} 0 R] >>')
        pdf.obj(raiz, f'<< /Type /Pages /Kids [{pagina} 0 R] /Count 1 >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)
        im, = self.ejecutar(self.ruta, 80)
        self.vectorial()
        esperado = np.full((40, 80, 3), 255)
        esperado[10:30, 10:70] = [0, 0, 255]
        np.testing.assert_equal(im, esperado)

    def test_apuesta_fallida(self):
        # Los tramos de un lote se traducen a la vez empezando cada uno donde parece que acaba un operador.
        # Dentro de una cadena con paréntesis anidados, «re » lo parece y no lo es: el tramo anterior se queda
        # con la cadena a medias, se nota, y ese lote se traduce de corrido. El dibujo no cambia.
        unidad = '0 0 1 rg 5 5 30 10 re f* BT /F1 4 Tf 3 Tr 1 1 Td (a re (b) f l m re ) Tj ET '
        documento(self.ruta, [unidad * (1100000 // len(unidad))], recursos='<< /Font << /F1 3 0 R >> >>', objetos=[FUENTE])
        esperado = np.full((40, 80, 3), 255)
        esperado[10:30, 10:70] = [0, 0, 255]
        with patch.dict(os.environ, {'QUIJOTE_TROZO': '1024'}):
            im, = self.ejecutar(self.ruta, 80)
        self.vectorial()
        self.assertIn('traducidos de corrido', self.traza)
        np.testing.assert_equal(im, esperado)

    def test_compresiones(self):
        # El mismo contenido sin comprimir, con bloques almacenados (nivel 0), con Huffman fijo y dinámico:
        # mismos píxeles. Cubre las tres clases de bloque Deflate y la decodificación en paralelo.
        v = generar.ovillo_agujas(60_000).reshape(-1, 6)
        texto = '0.1 0.1 0.35 rg\n' + ''.join('%.4f %.4f m %.4f %.4f l %.4f %.4f l h\n' % tuple(r) for r in v.tolist()) + 'f\n'
        crudo = texto.encode()
        fijo = zlib.compressobj(9, zlib.DEFLATED, 15, 9, zlib.Z_FIXED)
        variantes = [('', crudo), ('/Filter /FlateDecode', zlib.compress(crudo, 0)),
                     ('/Filter /FlateDecode', fijo.compress(crudo) + fijo.flush()),
                     ('/Filter /FlateDecode', zlib.compress(crudo, 6)),
                     ('/Filter [/ASCIIHexDecode /FlateDecode]', zlib.compress(crudo, 9).hex().encode() + b'>')]
        imagenes = []
        for dic, datos in variantes:
            pdf = PDF(self.ruta)
            catalogo, raiz, pagina, flujo = pdf.ids(4)
            pdf.small_stream(flujo, dic, datos)
            pdf.obj(pagina, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 14400 14400] /Resources << >> '
                            f'/Contents {flujo} 0 R >>')
            pdf.obj(raiz, f'<< /Type /Pages /Kids [{pagina} 0 R] /Count 1 >>')
            pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
            pdf.close(catalogo)
            im, = self.ejecutar(self.ruta, 300)
            self.vectorial()
            imagenes.append(im)
        for im in imagenes[1:]:
            np.testing.assert_equal(im, imagenes[0])
        self.assertLess(imagenes[0].mean(), 250)

    def test_actualizacion_incremental(self):
        # Una sección xref añadida al final sustituye el contenido de la página: manda la más reciente.
        documento(self.ruta, ['1 0 0 rg 0 0 40 20 re f'])
        datos = self.ruta.read_bytes()
        previo = int(datos.rsplit(b'startxref', 1)[1].split()[0])
        nuevo = b'0 0 1 rg 0 0 40 20 re f'
        pos = len(datos)
        datos += b'4 0 obj\n<< /Length %d >>\nstream\n%s\nendstream\nendobj\n' % (len(nuevo), nuevo)
        xref = len(datos)
        datos += (b'xref\n4 1\n%010d 00000 n \ntrailer\n<< /Size 6 /Root 1 0 R /Prev %d >>\nstartxref\n%d\n%%%%EOF\n'
                  % (pos, previo, xref))
        self.ruta.write_bytes(datos)
        im, = self.igual_que_mupdf(self.ruta, 80)
        np.testing.assert_equal(im, np.full((40, 80, 3), [0, 0, 255]))
        self.sin_mupdf_puro()

    def test_xref_rota(self):
        # startxref apunta a cualquier parte: el lector propio se retira y MuPDF repara el fichero.
        documento(self.ruta, ['0 1 0 rg 0 0 40 20 re f'])
        datos = self.ruta.read_bytes()
        cabeza, cola = datos.rsplit(b'startxref', 1)
        self.ruta.write_bytes(cabeza + b'startxref\n7\n%%EOF\n')
        im, = self.igual_que_mupdf(self.ruta, 80)
        np.testing.assert_equal(im, np.full((40, 80, 3), [0, 255, 0]))
        self.assertIn('se usa MuPDF', self.traza)

    def test_sintaxis_poco_habitual(self):
        # Nombres con escapes, cadenas hexadecimales, números sin cero inicial, comentarios, sin saltos de
        # línea, claves en otro orden y una referencia a /Length.
        pdf = PDF(self.ruta)
        catalogo, raiz, pagina, flujo, fuente, largo = pdf.ids(6)
        contenido = (b'%c\n.5 .25 0 rg 0 0 40 20 re f q 1 0 0 1 2 3 cm 0 g BT/F#31 9 Tf<486f6c61>Tj ET Q'
                     b'[]0 d 1 0 0 RG 1 1 m 39 19 l S')
        pdf.obj(flujo, b'<</Length %d 0 R>>stream\r\n' % largo + contenido + b'\nendstream')
        pdf.obj(largo, str(len(contenido)))
        pdf.obj(fuente, '<</BaseFont/Helvetica/Subtype/Type1/Type/Font>>')
        pdf.obj(pagina, f'<</Contents {flujo} 0 R/Resources<</Font<</F1 {fuente} 0 R>>>>/MediaBox[0 0 40 20]'
                        f'/Parent {raiz} 0 R/Type/Page>>')
        pdf.obj(raiz, f'<</Count 1/Kids[{pagina} 0 R]/Type/Pages>>')
        pdf.obj(catalogo, f'<</Pages {raiz} 0 R/Type/Catalog>>')
        pdf.close(catalogo)
        self.igual_que_mupdf(self.ruta, 320)
        self.sin_mupdf_puro()

    def test_arbol_de_paginas_ancho_y_profundo(self):
        # Herencia de MediaBox, Rotate y Resources a través de un árbol equilibrado de tres niveles.
        pdf = PDF(self.ruta, objstm=7, nbuckets=5, seed=1)
        catalogo, raiz = pdf.ids(2)
        ramas, total = [], 0
        for r in range(4):
            rama = pdf.alloc()
            hojas = []
            for h in range(3 + r):
                pagina, flujo = pdf.ids(2)
                g = (total % 7) / 7
                pdf.small_stream(flujo, '', f'{g:.3f} g 0 0 400 400 re f')
                propio = f' /MediaBox [0 0 {30 + total} 20]' if total % 3 == 0 else ''
                pdf.obj_c(pagina, f'<< /Type /Page /Parent {rama} 0 R{propio} /Contents {flujo} 0 R >>')
                hojas.append(f'{pagina} 0 R')
                total += 1
            giro = f' /Rotate {90 * r}' if r else ''
            pdf.obj_c(rama, f'<< /Type /Pages /Parent {raiz} 0 R /Kids [{" ".join(hojas)}] /Count {len(hojas)}{giro} >>')
            ramas.append(f'{rama} 0 R')
        pdf.obj_c(raiz, f'<< /Type /Pages /Kids [{" ".join(ramas)}] /Count {total} /MediaBox [0 0 50 70] '
                        f'/Resources << >> >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)
        self.igual_que_mupdf(self.ruta, 90, tuple(range(total, 0, -1)))
        self.assertEqual(self.eventos[1]['paginas'], total)

    def test_agujero_por_sentido_opuesto(self):
        # Un rectángulo exterior con otro interior de sentido opuesto debe dejar un agujero blanco
        # incluso cuando la página entera pasa por la ruta vectorial.
        agujas = '\n'.join(f'1 {0.01 + i * 0.0005:.5f} m 2 {0.01 + i * 0.0005:.5f} l 1 {0.0102 + i * 0.0005:.5f} l h'
                           for i in range(600))
        contenido = (f'0 0 1 rg\n{agujas}\nf\n'
                     '1 0 0 rg\n'
                     '10 10 80 80 re\n'
                     '70 30 -40 40 re\n'
                     'f\n')
        documento(self.ruta, [contenido], w=100, h=100)
        im, = self.ejecutar(self.ruta, 100)
        self.vectorial()
        # Centro del agujero: blanco; anillo exterior: rojo.
        np.testing.assert_equal(im[50, 50], [255, 255, 255])
        np.testing.assert_equal(im[20, 50], [255, 0, 0])

    def test_malla_con_bbox(self):
        # Una malla de tipo 5 grande con /BBox debe quedar recortada a la caja.
        G = 400
        pdf = PDF(self.ruta)
        catalogo, raiz, pagina, sh, contenido = pdf.ids(5)
        shd = ('/ShadingType 5 /ColorSpace /DeviceRGB /BitsPerCoordinate 16 /BitsPerComponent 8 '
               f'/VerticesPerRow {G} /Decode [0 100 0 100 0 1 0 1 0 1] /BBox [25 25 75 75]')
        dt = np.dtype([('x', '>u2'), ('y', '>u2'), ('r', 'u1'), ('g', 'u1'), ('b', 'u1')])
        u = np.linspace(0, 65535, G).astype(np.uint16)
        a = np.empty((G, G), dtype=dt)
        a['x'] = u[None, :]
        a['y'] = u[:, None]
        a['r'] = 40
        a['g'] = 120
        a['b'] = 220
        pdf.stream(sh, shd, [a.tobytes()], compress=False)
        pdf.small_stream(contenido, '', '/S sh')
        pdf.obj(pagina, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 100 100] '
                        f'/Resources << /Shading << /S {sh} 0 R >> >> /Contents {contenido} 0 R >>')
        pdf.obj(raiz, f'<< /Type /Pages /Kids [{pagina} 0 R] /Count 1 >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)
        im, = self.ejecutar(self.ruta, 100)
        self.sin_mupdf_puro()
        self.assertIn('malla:', self.traza)
        # Fuera de [25, 75] x [25, 75] debe quedar blanco; dentro, azul.
        np.testing.assert_equal(im[10, 10], [255, 255, 255])
        np.testing.assert_equal(im[90, 90], [255, 255, 255])
        np.testing.assert_allclose(im[50, 50], [40, 120, 220], atol=1)

    def test_forma_compartida_multipagina(self):
        # La página 1 dibuja un formulario aislado una sola vez y la página 2 lo despliega en cascada:
        # la clasificación de la primera página no debe impedir acelerar la segunda.
        pdf = PDF(self.ruta)
        catalogo, raiz, p1, p2, c1, c2 = pdf.ids(6)
        hoja = pdf.alloc()
        pdf.stream(hoja, '/Type /XObject /Subtype /Form /BBox [0 0 100 100] '
                         '/Group << /S /Transparency /I true /CS /DeviceRGB >> /Resources << >>',
                   ['0.2 0.5 0.8 rg 10 10 80 80 re f'])
        prev = hoja
        for _ in range(4):
            f = pdf.alloc()
            ops = ' '.join(f'q 0.5 0 0 0.5 {x} {y} cm /F Do Q' for x in (0, 50) for y in (0, 50))
            pdf.stream(f, '/Type /XObject /Subtype /Form /BBox [0 0 100 100] '
                          '/Group << /S /Transparency /I true /CS /DeviceRGB >> '
                          f'/Resources << /XObject << /F {prev} 0 R >> >>', [ops])
            prev = f
        pdf.small_stream(c1, '', '/F Do')
        pdf.small_stream(c2, '', '/Top Do')
        pdf.obj(p1, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 100 100] '
                    f'/Resources << /XObject << /F {hoja} 0 R >> >> /Contents {c1} 0 R >>')
        pdf.obj(p2, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 100 100] '
                    f'/Resources << /XObject << /Top {prev} 0 R >> >> /Contents {c2} 0 R >>')
        pdf.obj(raiz, f'<< /Type /Pages /Kids [{p1} 0 R {p2} 0 R] /Count 2 >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)
        im1, im2 = self.ejecutar(self.ruta, 100, (1, 2))
        self.sin_mupdf_puro()
        self.assertIn('formularios en cascada', self.traza)
        self.assertLess(im1.mean(), 240)
        self.assertLess(im2.mean(), 240)

    def test_funcion_julia(self):
        # Función PostScript tipo 4 para un conjunto de Julia (sin relación con Mandelbrot),
        # verificando la compilación general de bucles desenrollados.
        iters = 80
        paso = ('2 copy dup mul exch dup mul add 4 lt '
                '{2 copy mul 2 mul 0.27015 add 3 1 roll dup mul exch dup mul exch sub -0.7 add exch '
                '3 -1 roll 1 add 3 1 roll} if\n')
        codigo = '{ 0 3 1 roll\n' + paso * iters + f'pop pop {iters} div dup dup 1 exch sub }}'
        pdf = PDF(self.ruta)
        catalogo, raiz, pagina, fn, sh, contenido = pdf.ids(6)
        pdf.stream(fn, '/FunctionType 4 /Domain [-1.5 1.5 -1.5 1.5] /Range [0 1 0 1 0 1]', [codigo])
        pdf.obj(sh, f'<< /ShadingType 1 /ColorSpace /DeviceRGB /Domain [-1.5 1.5 -1.5 1.5] '
                    f'/Matrix [100 0 0 100 150 150] /Function {fn} 0 R >>')
        pdf.small_stream(contenido, '', '/Sh sh')
        pdf.obj(pagina, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 300 300] '
                        f'/Resources << /Shading << /Sh {sh} 0 R >> >> /Contents {contenido} 0 R >>')
        pdf.obj(raiz, f'<< /Type /Pages /Kids [{pagina} 0 R] /Count 1 >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)
        N = 120
        im, = self.ejecutar(self.ruta, N)
        self.assertIn('con bloque reenrollado', self.traza)
        xs = (np.arange(N) + 0.5) * 3.0 / N - 1.5
        ys = 1.5 - (np.arange(N) + 0.5) * 3.0 / N
        zx, zy = np.meshgrid(xs, ys)
        cnt = np.zeros_like(zx)
        for _ in range(iters):
            vivos = zx * zx + zy * zy < 4.0
            nx = zx * zx - zy * zy - 0.7
            ny = 2.0 * zx * zy + 0.27015
            zx = np.where(vivos, nx, zx)
            zy = np.where(vivos, ny, zy)
            cnt += vivos
        v = cnt / iters
        esp = np.stack([v, v, 1.0 - v], axis=2)
        esp = (np.clip(esp, 0, 1) * 255 + 0.5).astype(np.int16)
        self.assertLess(np.abs(im.astype(np.int16) - esp).mean(), 0.2)

    def test_agujas_vertices_permutados(self):
        # La base corta no está entre el primer y tercer vértice (orden permutado: punta, base0, base1).
        lineas = ['0 1 0 rg']
        for i in range(1024):
            y = 2.05 + i * 0.0008
            lineas.append(f'9 {y + 0.0003:.4f} m 1 {y + 0.0006:.4f} l 1 {y:.4f} l h')
        documento(self.ruta, ['\n'.join(lineas) + '\nf'], 10, 5)
        im, = self.ejecutar(self.ruta, 10)
        self.vectorial()
        esperado = np.full((5, 10, 3), 255.0)
        blanco = 255.0 * np.exp(-1024 * 0.0006 * (1 - (np.arange(8) + 0.5) / 8))
        esperado[2, 1:9, 0] = esperado[2, 1:9, 2] = blanco
        np.testing.assert_allclose(im, esperado, atol=1.5)

    def test_guiones_cuatro_elementos(self):
        # Array de guiones de cuatro elementos [on1 off1 on2 off2]: fracción esperada = (1 + 2) / (1 + 3 + 2 + 4) = 0.3.
        contenido = ('0 J 1 0 0 RG 20 w [0.0001 0.0003 0.0002 0.0004] 0 d '
                     '0 10 m 40 10 l S')
        documento(self.ruta, [contenido], w=40, h=20)
        im, = self.ejecutar(self.ruta, 80)
        self.vectorial()
        esperado = np.full((40, 80, 3), [255, int(round(255 * 0.7)), int(round(255 * 0.7))], np.uint8)
        np.testing.assert_allclose(im, esperado, atol=1)


# ----------------------------------------------------------------------------------------- Quijote II

MODOS = ['Normal', 'Multiply', 'Screen', 'Overlay', 'Darken', 'Lighten', 'ColorDodge', 'ColorBurn', 'HardLight',
         'SoftLight', 'Difference', 'Exclusion', 'Hue', 'Saturation', 'Color', 'Luminosity']


class Segunda(Quijote):
    """Lo que cambió en la versión 2: la tubería de Deflate, el compositor de cascadas, el JIT y la xref en paralelo."""

    def test_version(self):
        documento(self.ruta, ['0 0 1 rg 0 0 40 20 re f'])
        self.ejecutar(self.ruta, 40)
        self.assertEqual(self.eventos[0]['nombre'], 'Quijote')
        self.assertRegex(self.eventos[0]['version'], r'^2 \+ MuPDF \d')

    def pagina_con(self, dic, datos, caja=14400, recursos='<< >>', extra=()):
        pdf = PDF(self.ruta)
        catalogo, raiz, pagina, flujo = pdf.ids(4)
        for cuerpo in extra:
            num = pdf.alloc()
            pdf.small_stream(num, cuerpo[0], cuerpo[1])
        pdf.small_stream(flujo, dic, datos)
        pdf.obj(pagina, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 {caja} {caja}] /Resources {recursos} '
                        f'/Contents {flujo} 0 R >>')
        pdf.obj(raiz, f'<< /Type /Pages /Kids [{pagina} 0 R] /Count 1 >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)

    @staticmethod
    def deflate_variantes(crudo):
        """El mismo texto comprimido de todas las maneras que da zlib: cada una estresa algo distinto de la tubería."""
        def con(nivel=6, bits=15, estrategia=zlib.Z_DEFAULT_STRATEGY, cada=0, modo=zlib.Z_FULL_FLUSH):
            c = zlib.compressobj(nivel, zlib.DEFLATED, bits, 9, estrategia)
            if not cada:
                return c.compress(crudo) + c.flush()
            partes = []
            for i in range(0, len(crudo), cada):
                partes.append(c.compress(crudo[i:i + cada]))
                partes.append(c.flush(modo))  # deja un bloque almacenado vacío: frontera de byte
            return b''.join(partes) + c.flush()
        return {
            'almacenado': con(0),
            'nivel 1': con(1),
            'nivel 9': con(9),
            'Huffman fijo': con(9, estrategia=zlib.Z_FIXED),
            'solo Huffman': con(6, estrategia=zlib.Z_HUFFMAN_ONLY),
            'RLE (distancia 1)': con(6, estrategia=zlib.Z_RLE),
            'ventana de 512': con(6, bits=9),
            'bloques cortos': con(6, cada=3000),
            'vaciados parciales': con(1, cada=70_001, modo=zlib.Z_SYNC_FLUSH),
        }

    def test_deflate_de_todas_las_maneras(self):
        # Zonas que comprimen mil veces (el mismo rectángulo repetido) entre zonas que apenas comprimen (agujas
        # con decimales): las partes de la tubería salen de tamaños muy distintos y algunas no caben en su ranura.
        v = generar.ovillo_agujas(45_000).reshape(-1, 6)
        agujas = ['%.4f %.4f m %.4f %.4f l %.4f %.4f l h\n' % tuple(r) for r in v.tolist()]
        tercios = [''.join(agujas[i::3]) for i in range(3)]
        texto = ('0.1 0.1 0.35 rg\n' + tercios[0] + 'f\n' + '0 0.6 0.2 rg 2000 3000 5000 900 re f\n' * 30_000 +
                 '0.1 0.1 0.35 rg\n' + tercios[1] + 'f\n' + '0.9 0.1 0 rg 9000 9000 2500 2500 re f\n' * 40_000 +
                 '0.1 0.1 0.35 rg\n' + tercios[2] + 'f\n')
        crudo = texto.encode()
        self.assertGreater(len(crudo), 4 << 20)
        self.pagina_con('', crudo)
        control, = self.ejecutar(self.ruta, 300)
        self.vectorial()
        self.assertGreater(control.std(), 20)
        for nombre, datos in self.deflate_variantes(crudo).items():
            self.pagina_con('/Filter /FlateDecode', datos)
            im, = self.ejecutar(self.ruta, 300)
            self.vectorial()
            np.testing.assert_equal(im, control, nombre)
        # Con el Adler-32 del final cambiado, el contenido no vale: nada de dibujarlo como si tal cosa.
        roto = bytearray(zlib.compress(crudo, 6))
        roto[-1] ^= 0x55
        self.pagina_con('/Filter /FlateDecode', bytes(roto))
        self.ejecutar(self.ruta, 300)
        self.assertNotIn('ruta vectorial:', self.traza)

    def test_imagen_de_todas_las_maneras(self):
        # Una imagen de 17 Mpx con ruido, franjas lisas y un degradado, reducida por la tubería: mismos píxeles
        # se comprima como se comprima, y la media exacta de cada caja.
        w, h, lado = 5003, 3400, 211
        rng = np.random.default_rng(11)
        rgb = rng.integers(0, 256, (h, w, 3), dtype=np.uint8)
        rgb[400:1300] = [200, 30, 90]
        rgb[2000:2600, :, 1] = (np.arange(w) * 255 // w).astype(np.uint8)
        crudo = rgb.tobytes()
        dic = f'/Type /XObject /Subtype /Image /Width {w} /Height {h} /ColorSpace /DeviceRGB /BitsPerComponent 8'
        variantes = {'sin filtro': crudo, **self.deflate_variantes(crudo)}
        for nombre in ('nivel 9', 'solo Huffman', 'ventana de 512', 'bloques cortos'):  # lentas de generar y ya cubiertas
            del variantes[nombre]
        variantes['bloques de 1 MB'] = b''.join(
            [(c := zlib.compressobj(1)).compress(b'')] +
            [c.compress(crudo[i:i + (1 << 20)]) + c.flush(zlib.Z_FULL_FLUSH) for i in range(0, len(crudo), 1 << 20)] + [c.flush()])
        control = None
        for nombre, datos in variantes.items():
            pdf = PDF(self.ruta)
            catalogo, raiz, pagina, flujo, imagen = pdf.ids(5)
            pdf.small_stream(imagen, dic + ('' if nombre == 'sin filtro' else ' /Filter /FlateDecode'), datos)
            pdf.small_stream(flujo, '', f'q {w} 0 0 {h} 0 0 cm /Im Do Q')
            pdf.obj(pagina, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 {w} {h}] '
                            f'/Resources << /XObject << /Im {imagen} 0 R >> >> /Contents {flujo} 0 R >>')
            pdf.obj(raiz, f'<< /Type /Pages /Kids [{pagina} 0 R] /Count 1 >>')
            pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
            pdf.close(catalogo)
            im, = self.ejecutar(self.ruta, lado)
            self.assertIn('reducida', self.traza, nombre)
            self.sin_mupdf_puro()
            if control is None:
                control = im
                alto = im.shape[0]
                bx = np.rint(np.arange(lado + 1) * w / lado).astype(int)
                by = np.rint(np.arange(alto + 1) * h / alto).astype(int)
                for j in range(0, alto, 7):
                    for i in range(0, lado, 5):
                        media = rgb[by[j]:by[j + 1], bx[i]:bx[i + 1]].mean((0, 1))
                        self.assertLessEqual(abs(im[j, i] - media).max(), .50001, (i, j))
            else:
                np.testing.assert_equal(im, control, nombre)

    def test_codigo_nativo_igual_que_interpretado(self):
        # El bloque reenrollado compilado a ARM64 da exactamente lo mismo que el intérprete por carriles.
        generar.gen_oraculo(self.ruta, iteraciones=400)
        nativo, = self.ejecutar(self.ruta, 301)
        if 'en código nativo' not in self.traza:
            self.skipTest('sin JIT en esta máquina o en esta compilación')
        with patch.dict(os.environ, {'QUIJOTE_SIN_JIT': '1'}):
            interpretado, = self.ejecutar(self.ruta, 301)
        self.assertNotIn('en código nativo', self.traza)
        np.testing.assert_equal(nativo, interpretado)
        self.assertGreater(nativo.std(), 20)

    def test_xref_en_paralelo(self):
        # Bastantes objetos como para que el stream de la xref pase de 1 MiB y se lea por partes.
        generar.gen_infinito(self.ruta, paginas=160_000, objstm=1500, seed=21, fractal_pagina=0, marcadores=False)
        paginas = (160_000, 1, 34_567)
        ims = self.ejecutar(self.ruta, 150, paginas)
        self.assertIn('tabla xref', self.traza)
        self.assertIn('índice del árbol', self.traza)
        self.sin_mupdf_puro()
        self.assertEqual(self.eventos[1]['paginas'], 160_000)
        controles = self.ejecutar(self.ruta, 150, paginas, motor='mupdf', limite=600)
        for im, control in zip(ims, controles):
            np.testing.assert_equal(im, control)

    def cascada(self, mascara, extra_gs='', pagina='/F4 Do', hoja_con_grupo=False):
        """Cuatro niveles de formularios aislados, cuatro usos por nivel: los 16 modos de mezcla, opacidades,
        una máscara suave por nivel y, al fondo, una hoja sin grupo que rellena y traza."""
        pdf = PDF(self.ruta)
        catalogo, raiz, pag, cont, hoja, funcion, sombra, grupo_m = pdf.ids(8)
        gs = [pdf.alloc() for _ in range(17)]
        pdf.small_stream(hoja, '/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << >>' +
                         (' /Group << /S /Transparency /I true /CS /DeviceRGB >>' if hoja_con_grupo else ''),
                         '0.9 0.2 0.1 rg 8 8 70 60 re f 0 0.3 0.8 RG 9 w 1 j 15 85 m 85 70 l 60 15 l S '
                         '0.2 0.7 0.3 rg 55 50 m 95 55 l 75 95 l h f')
        pdf.obj(funcion, mascara[1])
        pdf.obj(sombra, mascara[0].format(f=funcion))
        pdf.small_stream(grupo_m, '/Type /XObject /Subtype /Form /BBox [0 0 100 100] '
                                  f'/Group << /S /Transparency /CS /DeviceGray >> /Resources << /Shading << /S {sombra} 0 R >> >>',
                         'q /S sh Q')
        for i, modo in enumerate(MODOS):
            pdf.obj(gs[i], f'<< /Type /ExtGState /BM /{modo} /ca {0.55 + 0.03 * i:.2f} /CA {1 - 0.02 * i:.2f} >>')
        pdf.obj(gs[16], f'<< /BM /Multiply /ca 0.9 /SMask << /Type /Mask /S /Luminosity /G {grupo_m} 0 R >> {extra_gs} >>')
        previo = hoja
        for nivel in range(4):
            f = pdf.alloc()
            usos = []
            for j, (x, y, giro) in enumerate(((0, 0, 0.04), (38, 5, -0.07), (4, 36, 0.1), (40, 40, -0.02))):
                estado = 16 if j == 2 else (4 * nivel + j) % 16
                c, s = 0.6 * np.cos(giro), 0.6 * np.sin(giro)
                usos.append(f'q /G{estado} gs {c:.5f} {s:.5f} {-s:.5f} {c:.5f} {x} {y} cm /F Do Q')
            pdf.small_stream(f, '/Type /XObject /Subtype /Form /BBox [0 0 100 100] '
                                '/Group << /S /Transparency /I true /CS /DeviceRGB >> /Resources << '
                                f'/XObject << /F {previo} 0 R >> /ExtGState << '
                                + ' '.join(f'/G{i} {n} 0 R' for i, n in enumerate(gs)) + ' >> >>', ' '.join(usos))
            previo = f
        pdf.small_stream(cont, '', pagina)
        pdf.obj(pag, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceRGB >> '
                     f'/Resources << /XObject << /F4 {previo} 0 R >> >> /Contents {cont} 0 R >>')
        pdf.obj(raiz, f'<< /Type /Pages /Kids [{pag} 0 R] /Count 1 >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)

    RADIAL = ('<< /ShadingType 3 /ColorSpace /DeviceGray /Coords [50 50 0 50 50 60] /Extend [true true] /Function {f} 0 R >>',
              '<< /FunctionType 2 /Domain [0 1] /C0 [1] /C1 [0.1] /N 1.5 >>')
    EXCENTRICO = ('<< /ShadingType 3 /ColorSpace /DeviceRGB /Coords [30 40 5 60 55 45] /Extend [false true] /Function {f} 0 R >>',
                  '<< /FunctionType 2 /Domain [0 1] /C0 [1 0.9 0.2] /C1 [0.1 0.3 1] /N 1 >>')
    AXIAL = ('<< /ShadingType 2 /ColorSpace /DeviceGray /Coords [10 20 90 70] /Extend [true false] /Function {f} 0 R >>',
             '<< /FunctionType 3 /Domain [0 1] /Bounds [0.3 0.7] /Encode [0 1 1 0 0 1] /Functions ['
             '<< /FunctionType 2 /Domain [0 1] /C0 [0] /C1 [1] /N 1 >> << /FunctionType 2 /Domain [0 1] /C0 [0.2] /C1 [1] /N 2 >> '
             '<< /FunctionType 2 /Domain [0 1] /C0 [0.2] /C1 [0.9] /N 0.5 >>] >>')

    def verdad(self, lado, factor=8):
        fino, = self.ejecutar(self.ruta, lado * factor, motor='mupdf')
        return fino.reshape(lado, factor, lado, factor, 3).mean((1, 3))

    def test_cascada_compuesta(self):
        # El compositor propio frente a MuPDF a ocho veces la resolución, promediado. Los modos de mezcla, las
        # opacidades (ca en rellenos y grupos, CA en trazos) y las máscaras tienen que salir como en MuPDF.
        lado = 200
        for nombre, mascara in (('radial', self.RADIAL), ('excéntrico', self.EXCENTRICO), ('axial', self.AXIAL)):
            self.cascada(mascara)
            im, = self.ejecutar(self.ruta, lado)
            self.sin_mupdf_puro()
            self.assertIn('4 se componen sin intérprete', self.traza, nombre)
            self.assertIn('capas de', self.traza)
            self.assertIn('compuesto en su sitio', self.traza)
            self.assertNotIn('máscara', self.traza)  # calculada directamente, sin dibujarla con MuPDF
            verdad = self.verdad(lado)
            error = abs(im - verdad)
            self.assertLess(error.mean(), 4, nombre)
            self.assertLess(abs(im.mean((0, 1)) - verdad.mean((0, 1))).max(), 2, nombre)
            self.assertGreater(np.corrcoef(im.ravel(), verdad.ravel())[0, 1], .99, nombre)
            self.assertGreater(verdad.std(), 30)

    def test_cascada_girada_y_recortada(self):
        # El formulario de arriba girado y saliéndose de la página: se compone solo la ventana que se ve.
        lado = 200
        self.cascada(self.RADIAL, pagina='q 1.2 0.5 -0.5 1.2 20 -30 cm /F4 Do Q')
        im, = self.ejecutar(self.ruta, lado)
        self.assertIn('compuesto en su sitio', self.traza)
        verdad = self.verdad(lado)
        self.assertLess(abs(im - verdad).mean(), 4)
        self.assertGreater(np.corrcoef(im.ravel(), verdad.ravel())[0, 1], .99)

    def test_cascada_que_no_se_compone(self):
        # Un estado gráfico con algo más que transparencia (aquí, un grosor de línea que heredarían los hijos) o
        # una máscara que no es un simple sombreado: esos formularios vuelven a MuPDF, y el dibujo sigue saliendo.
        lado = 200
        self.cascada(self.RADIAL, extra_gs='/LW 3')
        im, = self.ejecutar(self.ruta, lado)
        self.sin_mupdf_puro()
        self.assertIn('0 se componen sin intérprete', self.traza)
        verdad = self.verdad(lado)
        self.assertLess(abs(im - verdad).mean(), 8)
        self.assertGreater(np.corrcoef(im.ravel(), verdad.ravel())[0, 1], .97)
        # Con la hoja convertida en grupo aislado ya no va por capas, sino como una textura más.
        self.cascada(self.AXIAL, hoja_con_grupo=True)
        im, = self.ejecutar(self.ruta, lado)
        self.assertIn('4 se componen sin intérprete', self.traza)
        self.assertNotIn('capas de', self.traza)
        verdad = self.verdad(lado)
        self.assertLess(abs(im - verdad).mean(), 3.5)

    def test_fractal_mejor_que_antes(self):
        # Profundidad seis, como en las notas del proyecto: la versión 1 se quedaba a 8,6 de MuPDF a cuatro
        # veces la resolución; el compositor propio no puede quedar peor.
        generar.gen_fractal(self.ruta, profundidad=6, curvas=40)
        im, = self.ejecutar(self.ruta, 500)
        self.assertIn('se componen sin intérprete', self.traza)
        verdad = self.verdad(500, 4)
        self.assertLess(abs(im - verdad).mean(), 7)
        self.assertLess(abs(im.mean() - verdad.mean()), 4)
        self.assertGreater(np.corrcoef(im.ravel(), verdad.ravel())[0, 1], .93)


    def test_decode_identidad(self):
        # La identidad explícita es la misma transformación que omitir /Decode.
        dic = ('/Type /XObject /Subtype /Image /Width 4000 /Height 4000 '
               '/ColorSpace /DeviceGray /BitsPerComponent 8 /Decode [0.0 1] ')
        gris = bytes([23, 201]) * 8000000
        for filtro, datos in [('', gris), ('/Filter [/FlateDecode]', zlib.compress(gris, 1))]:
            documento(self.ruta, ['q 1 0 0 1 0 0 cm /Foto Do Q'], 1, 1,
                      '<< /XObject << /Foto 3 0 R >> >>', objetos=[(dic + filtro, datos)])
            im, = self.ejecutar(self.ruta, 100)
            self.assertIn('reducida', self.traza)
            self.sin_mupdf_puro()
            self.assertTrue((im == 112).all())

    def test_funcion_jit_impar_y_ciclo(self):
        # Bucle compilado en tamaño impar (101x101) con órbita periódica: coincide exacto con el intérprete
        # y con la referencia analítica.
        iters = 200
        paso = ('2 copy dup mul exch dup mul add 4 lt '
                '{2 copy mul 2 mul 3 1 roll dup mul exch dup mul exch sub -1 add exch '
                '3 -1 roll 1 add 3 1 roll} if\n')
        codigo = '{ 0 3 1 roll\n' + paso * iters + f'pop pop {iters} div dup dup }}'
        pdf = PDF(self.ruta)
        catalogo, raiz, pagina, fn, sh, contenido = pdf.ids(6)
        pdf.stream(fn, '/FunctionType 4 /Domain [-1.5 1.5 -1.5 1.5] /Range [0 1 0 1 0 1]', [codigo])
        pdf.obj(sh, f'<< /ShadingType 1 /ColorSpace /DeviceRGB /Domain [-1.5 1.5 -1.5 1.5] '
                    f'/Matrix [100 0 0 100 150 150] /Function {fn} 0 R >>')
        pdf.small_stream(contenido, '', '/Sh sh')
        pdf.obj(pagina, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 300 300] '
                        f'/Resources << /Shading << /Sh {sh} 0 R >> >> /Contents {contenido} 0 R >>')
        pdf.obj(raiz, f'<< /Type /Pages /Kids [{pagina} 0 R] /Count 1 >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)
        N = 101
        im, = self.ejecutar(self.ruta, N)
        self.assertIn('con bloque reenrollado', self.traza)
        with patch.dict(os.environ, {'QUIJOTE_SIN_JIT': '1'}):
            interp, = self.ejecutar(self.ruta, N)
        np.testing.assert_equal(im, interp)
        xs = (np.arange(N) + 0.5) * 3.0 / N - 1.5
        ys = 1.5 - (np.arange(N) + 0.5) * 3.0 / N
        zx, zy = np.meshgrid(xs, ys)
        cnt = np.zeros_like(zx)
        for _ in range(iters):
            vivos = zx * zx + zy * zy < 4.0
            nx = zx * zx - zy * zy - 1.0
            ny = 2.0 * zx * zy
            zx = np.where(vivos, nx, zx)
            zy = np.where(vivos, ny, zy)
            cnt += vivos
        v = cnt / iters
        esp = (np.clip(np.stack([v, v, v], axis=2), 0, 1) * 255 + 0.5).astype(np.int16)
        self.assertEqual(np.abs(im - esp).max(), 0)

    def test_arbol_escapes_en_objstm(self):
        # Nodos /Pages dentro de object streams con escapes `#xx` y comentarios `%`: el escáner rápido
        # debe ceder al analizador general sin perder ninguna página ni atributo heredado.
        pdf = PDF(self.ruta, objstm=5, nbuckets=7, seed=3)
        catalogo, raiz = pdf.ids(2)
        N = 120
        nodos = [raiz] + [pdf.alloc() for _ in range(N - 1)]
        for k in range(N):
            pag, flujo = pdf.ids(2)
            g = (k % 5) / 4
            pdf.small_stream(flujo, '', f'{g:.3f} g 0 0 100 100 re f')
            pdf.obj_c(pag, f'<< /Type /Page /Parent {nodos[k]} 0 R /Contents {flujo} 0 R >>')
            kids = f'[{pag} 0 R {nodos[k + 1]} 0 R]' if k + 1 < N else f'[{pag} 0 R]'
            padre = f' /Parent {nodos[k - 1]} 0 R' if k > 0 else ''
            extra = ' /MediaBox [0 0 40 20] /Resources << >>' if k == 0 else ''
            if k % 3 == 1:
                dic = f'<< /Type /Pages{padre} /K#69ds {kids} /Count {N - k}{extra} >>'
            elif k % 3 == 2:
                dic = f'<< /Type /Pages{padre} % comentario\n /Kids {kids} /Count {N - k}{extra} >>'
            else:
                dic = f'<< /Type /Pages{padre} /Kids {kids} /Count {N - k}{extra} >>'
            pdf.obj_c(nodos[k], dic)
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)
        self.igual_que_mupdf(self.ruta, 80, (1, 60, 120))
        self.assertIn('índice del árbol', self.traza)

    def test_arbol_kids_indirecto_en_objstm(self):
        # Un nodo /Pages en un object stream cuyo /Kids es una referencia indirecta a un array debe caer
        # limpiamente al recorrido general sin contar el subárbol como una sola página.
        pdf = PDF(self.ruta, objstm=4, nbuckets=3, seed=7)
        catalogo, raiz, rama, lista_kids = pdf.ids(4)
        pags = []
        for k in range(3):
            pag, flujo = pdf.ids(2)
            g = k / 2
            pdf.small_stream(flujo, '', f'{g:.3f} g 0 0 40 40 re f')
            pdf.obj_c(pag, f'<< /Type /Page /Parent {rama} 0 R /Contents {flujo} 0 R >>')
            pags.append(pag)
        pdf.obj_c(lista_kids, '[' + ' '.join(f'{p} 0 R' for p in pags) + ']')
        pdf.obj_c(rama, f'<< /Type /Pages /Parent {raiz} 0 R /Kids {lista_kids} 0 R /Count {len(pags)} >>')
        pdf.obj_c(raiz, f'<< /Type /Pages /Kids [{rama} 0 R] /Count {len(pags)} /MediaBox [0 0 40 40] /Resources << >> >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)
        self.igual_que_mupdf(self.ruta, 60, (1, 2, 3))
        self.assertEqual(self.eventos[1]['paginas'], 3)

    def test_cascada_hoja_hereda_estado(self):
        # Hoja sin grupo que rellena sin establecer color propio: hereda el color de cada llamante, así que
        # no puede descomponerse en capas cacheadas independientes del estado padre.
        pdf = PDF(self.ruta)
        catalogo, raiz, pag, cont, hoja, padre = pdf.ids(6)
        pdf.small_stream(hoja, '/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << >>',
                         '10 10 80 80 re f')
        # Tres niveles para superar el umbral de cascada, con colores de relleno distintos al llamar a la hoja.
        pdf.small_stream(padre, '/Type /XObject /Subtype /Form /BBox [0 0 100 100] '
                                '/Group << /S /Transparency /I true /CS /DeviceRGB >> '
                                f'/Resources << /XObject << /H {hoja} 0 R >> >>',
                         'q 0.9 0.1 0.1 rg 0.5 0 0 0.5 0 0 cm /H Do Q '
                         'q 0.1 0.2 0.9 rg 0.5 0 0 0.5 50 0 cm /H Do Q '
                         'q 0.1 0.8 0.2 rg 0.5 0 0 0.5 0 50 cm /H Do Q '
                         'q 0.9 0.8 0.1 rg 0.5 0 0 0.5 50 50 cm /H Do Q')
        previo = padre
        for _ in range(3):
            f = pdf.alloc()
            pdf.small_stream(f, '/Type /XObject /Subtype /Form /BBox [0 0 100 100] '
                                '/Group << /S /Transparency /I true /CS /DeviceRGB >> '
                                f'/Resources << /XObject << /F {previo} 0 R >> >>',
                             'q 0.5 0 0 0.5 0 0 cm /F Do Q q 0.5 0 0 0.5 50 0 cm /F Do Q '
                             'q 0.5 0 0 0.5 0 50 cm /F Do Q q 0.5 0 0 0.5 50 50 cm /F Do Q')
            previo = f
        pdf.small_stream(cont, '', '/Top Do')
        pdf.obj(pag, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 100 100] '
                     f'/Resources << /XObject << /Top {previo} 0 R >> >> /Contents {cont} 0 R >>')
        pdf.obj(raiz, f'<< /Type /Pages /Kids [{pag} 0 R] /Count 1 >>')
        pdf.obj(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
        pdf.close(catalogo)
        im, = self.ejecutar(self.ruta, 240)
        self.assertNotIn('capas de', self.traza)
        verdad = self.verdad(240, 4)
        self.assertLess(abs(im - verdad).mean(), 2)
        self.assertGreater(np.corrcoef(im.ravel(), verdad.ravel())[0, 1], .999)


if __name__ == '__main__':
    unittest.main()
