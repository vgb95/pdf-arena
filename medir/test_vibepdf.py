"""Pruebas de vibe-pdf. Antes: `python3 medir/arena.py compilar`.

    python3 medir/test_vibepdf.py -v

Generan PDFs pequeños con el escritor de generar.py (varias semillas, tamaños raros,
rotaciones, imágenes, transparencia, object streams y /UserUnit) y comprueban que el
dibujo a baldosas coincide píxel a píxel con `lectores/bin/mupdf`. También prueban que
SIGTERM para la página, mata a los peones y deja limpio el directorio temporal.
"""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest

# Permite ejecutar el archivo directamente desde cualquier directorio.
_RAIZ = Path(__file__).resolve().parents[1]
if str(_RAIZ) not in sys.path:
    sys.path.insert(0, str(_RAIZ))

import numpy as np

import arena
import generar
from generar import PDF, Pluma

VIBE = Path(arena.BIN) / 'vibepdf'
MUPDF = Path(arena.BIN) / 'mupdf'
LIMPIAR = ('VIBEPDF_BALDOSA', 'VIBEPDF_TRABAJADORES', 'VIBEPDF_PROGRESO')


def crear_documento(ruta, semilla=None, objstm=0):
    """PDF de cinco páginas con tamaños, rotación, imagen, alfa y /UserUnit."""
    pluma = Pluma(semilla, 'prueba') if semilla is not None else None
    pdf = PDF(ruta, objstm=objstm, nbuckets=2 if objstm else 1, seed=semilla or 0, pluma=pluma)
    catalogo, raiz = pdf.ids(2)
    fuente = pdf.alloc()
    pdf.obj_c(fuente, '<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >>')
    imagen = pdf.alloc()
    # Imagen RGB 4x4 con un degradado raro, para que se note si se desplaza o se recorta.
    pixeles = bytes([
        255, 0, 0,   0, 255, 0,   0, 0, 255,   255, 255, 0,
        0, 255, 255, 255, 0, 255,  20, 40, 60,  90, 120, 150,
        10, 20, 30,   40, 50, 60,  70, 80, 90,  100, 110, 120,
        240, 230, 220, 210, 200, 190, 180, 170, 160, 150, 140, 130,
    ])
    pdf.small_stream(imagen, '/Type /XObject /Subtype /Image /Width 4 /Height 4 '
                             '/ColorSpace /DeviceRGB /BitsPerComponent 8', pixeles)
    estado_alfa = pdf.alloc()
    pdf.obj_c(estado_alfa, '<< /Type /ExtGState /ca 0.55 /CA 0.8 /BM /Multiply >>')

    paginas = [
        # (ancho, alto, rotación, userunit, recursos, contenido)
        (400, 300, 0, 1, '<< /Font << /F1 %d 0 R >> >>' % fuente, '''
            0.9 0.8 0.2 rg 10 20 380 260 re f
            0.1 0.4 0.7 rg 30 40 200 120 re f
            0.8 0.2 0.3 rg 120 150 180 100 re f
            q 20 200 300 80 re W n 0.2 0.7 0.3 rg 0 180 400 140 re f Q
            0 0 0 RG 3 w [12 5] 0 d 10 10 m 390 290 l S
            0.8 0 0.4 rg 60 60 m 160 220 260 80 340 240 c 300 40 80 30 60 60 c f
            BT /F1 28 Tf 220 50 Td (Prueba vibe-pdf 1) Tj ET
        '''),
        (333, 517, 90, 1, '<< /Font << /F1 %d 0 R >> /XObject << /Im %d 0 R >> >>' % (fuente, imagen), '''
            0.95 0.95 0.9 rg 0 0 333 517 re f
            q 180 0 0 140 40 120 cm /Im Do Q
            0.1 0.2 0.6 RG 2.5 w 10 10 100 100 re S
            20 400 m 310 480 l S
            BT /F1 22 Tf 30 300 Td (Rotada 90) Tj ET
            0.9 0.3 0.1 rg 250 200 40 240 re f
        '''),
        (600, 600, 0, 1, '<< /ExtGState << /GA %d 0 R >> >>' % estado_alfa, '''
            0.2 0.5 0.9 rg 40 40 320 320 re f
            q /GA gs 0.95 0.35 0.15 rg 240 180 320 320 re f Q
            0.1 0.7 0.4 rg 100 100 m 500 120 l 300 520 l h f
            0.85 0.85 0.1 RG 8 w 1 J 1 j 50 540 m 550 540 l S
        '''),
        (800, 200, 0, 1, '<< /Font << /F1 %d 0 R >> >>' % fuente, '''
            0.1 0.1 0.1 RG 0.5 w [1 3] 0 d 0 100 m 800 100 l S
            0.8 0.2 0.5 rg
            100 50 m 300 150 l 500 50 l 300 20 l h
            200 60 m 300 130 l 400 60 l 300 40 l h f*
            BT /F1 11 Tf 15 170 Td (Texto diminuto con acentos: áéíóú ñ) Tj ET
            0.1 0.6 0.8 rg 600 20 180 60 re f
        '''),
        (200, 100, 270, 2.5, '<< /Font << /F1 %d 0 R >> >>' % fuente, '''
            0.7 0.9 0.7 rg 0 0 200 100 re f
            0.2 0.1 0.5 rg 30 20 m 170 20 l 100 85 l h f
            BT /F1 14 Tf 35 40 Td (UserUnit 2.5) Tj ET
        '''),
    ]

    hijos = []
    for ancho, alto, rotacion, userunit, recursos, contenido in paginas:
        pagina = pdf.alloc()
        hijos.append(f'{pagina} 0 R')
        if pluma:
            # Con pluma, el contenido se reescribe y puede ir repartido en varios streams.
            texto = pluma.contenido(contenido)
            partes = [[t] for t in pluma.partir(texto, pluma.r.choice((1, 2, 3)))]
            refs = []
            for parte in partes:
                ref = pdf.alloc()
                pdf.stream(ref, '', parte)
                refs.append(ref)
            contenido_ref = '[' + ' '.join(f'{r} 0 R' for r in refs) + ']'
        else:
            flujo = pdf.alloc()
            pdf.stream(flujo, '', [contenido])
            contenido_ref = f'{flujo} 0 R'
        extra = '' if rotacion == 0 else f' /Rotate {rotacion}'
        if userunit != 1:
            extra += f' /UserUnit {userunit:g}'
        pdf.obj_c(pagina, f'<< /Type /Page /Parent {raiz} 0 R /MediaBox [0 0 {ancho} {alto}]{extra} '
                          f'/Resources {recursos} /Contents {contenido_ref} >>')
    pdf.obj_c(raiz, f'<< /Type /Pages /Kids [{" ".join(hijos)}] /Count {len(hijos)} >>')
    pdf.obj_c(catalogo, f'<< /Type /Catalog /Pages {raiz} 0 R >>')
    return pdf.close(catalogo)


def correr(binario, pdf, lado, prefijo, paginas, entorno_extra=None, timeout=90):
    entorno = os.environ.copy()
    for k in LIMPIAR:
        entorno.pop(k, None)
    if entorno_extra:
        entorno.update({k: str(v) for k, v in entorno_extra.items()})
    cmd = [str(binario), str(pdf), str(lado), str(prefijo), *map(str, paginas)]
    return subprocess.run(cmd, capture_output=True, text=True, env=entorno, timeout=timeout)


class VibePDF(unittest.TestCase):
    @unittest.skipUnless(VIBE.exists() and MUPDF.exists(),
                         'faltan lectores/bin/vibepdf o lectores/bin/mupdf (arena.py compilar)')
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)

    def comparar(self, pdf, lado, paginas, entorno_extra=None, nombre='x'):
        prefijo_ref = self.dir / f'{nombre}_ref'
        prefijo_vibe = self.dir / f'{nombre}_vibe'
        r_ref = correr(MUPDF, pdf, lado, prefijo_ref, paginas)
        self.assertEqual(r_ref.returncode, 0, r_ref.stderr)
        r_vibe = correr(VIBE, pdf, lado, prefijo_vibe, paginas, entorno_extra)
        self.assertEqual(r_vibe.returncode, 0, r_vibe.stderr + '\n' + r_vibe.stdout)
        eventos = [json.loads(l) for l in r_vibe.stdout.splitlines() if l.strip()]
        self.assertEqual(eventos[0].get('paso'), 'motor')
        self.assertEqual(eventos[0].get('nombre'), 'vibe-pdf')
        self.assertEqual(eventos[1].get('paso'), 'abrir')
        paginas_ev = [e for e in eventos if e.get('paso') == 'pagina']
        self.assertEqual([e['n'] for e in paginas_ev], list(paginas))
        for ev in paginas_ev:
            self.assertNotIn('error', ev)
            p = ev['n']
            ref = arena.leer_ppm(f'{prefijo_ref}_p{p}.ppm')
            vibe = arena.leer_ppm(f'{prefijo_vibe}_p{p}.ppm')
            self.assertEqual(list(vibe.shape[1::-1]), ev['px'])
            self.assertEqual(vibe.shape, ref.shape)
            np.testing.assert_array_equal(vibe, ref, err_msg=f'página {p}, lado {lado}')
        return eventos

    def test_por_defecto_baldosas_de_4(self):
        pdf = self.dir / 'formas.pdf'
        crear_documento(pdf)
        # 73 px de lado: 19 x 15 baldosas (285 peones) por página; tamaño no múltiplo de 4.
        self.comparar(pdf, 73, [1, 2, 3, 4, 5], nombre='defecto')

    def test_varias_semillas_y_object_streams(self):
        for i, semilla in enumerate((7, 12345, 860008013)):
            with self.subTest(semilla=semilla):
                pdf = self.dir / f'semilla_{semilla}.pdf'
                crear_documento(pdf, semilla=semilla, objstm=6 if i % 2 else 0)
                self.comparar(pdf, 83, [3, 1, 2, 4, 5],
                              {'VIBEPDF_BALDOSA': 7, 'VIBEPDF_TRABAJADORES': 2},
                              nombre=f's{semilla}')

    def test_baldosa_mas_grande_que_la_pagina(self):
        pdf = self.dir / 'grande.pdf'
        crear_documento(pdf, semilla=99)
        eventos = self.comparar(pdf, 120, [1, 2, 3, 4, 5],
                                {'VIBEPDF_BALDOSA': 2000, 'VIBEPDF_TRABAJADORES': 1},
                                nombre='grande')
        self.assertTrue(all(e['s'] >= 0 for e in eventos if e.get('paso') == 'pagina'))

    def test_sigterm_limpia_peones_y_temporales(self):
        pdf = self.dir / 'lento.pdf'
        crear_documento(pdf)
        tmp_propio = self.dir / 'tmp'
        tmp_propio.mkdir()
        entorno = os.environ.copy()
        for k in LIMPIAR:
            entorno.pop(k, None)
        entorno.update({'TMPDIR': str(tmp_propio), 'VIBEPDF_BALDOSA': '2',
                        'VIBEPDF_TRABAJADORES': '2'})
        prefijo = self.dir / 'lento'
        proc = subprocess.Popen([str(VIBE), str(pdf), '300', str(prefijo), '1'],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True, env=entorno)
        time.sleep(0.5)
        proc.send_signal(signal.SIGTERM)
        try:
            proc.communicate(timeout=6)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate()
            self.fail('vibe-pdf no atendió SIGTERM a tiempo')
        self.assertEqual(proc.returncode, 143)
        self.assertEqual(list(tmp_propio.iterdir()), [], 'quedaron restos en TMPDIR')
        self.assertFalse(Path(f'{prefijo}_p1.ppm').exists())

    @unittest.skipUnless((Path(arena.PDFS_DIR) / 'singularidad_babel.pdf').exists(),
                         'falta out/singularidad_babel.pdf')
    def test_babel_zoom_falla_como_mupdf(self):
        pdf = Path(arena.PDFS_DIR) / 'singularidad_babel.pdf'
        prefijo = self.dir / 'babel'
        entorno = os.environ.copy()
        for k in LIMPIAR:
            entorno.pop(k, None)
        entorno.update({'VIBEPDF_BALDOSA': '2000', 'VIBEPDF_TRABAJADORES': '1'})
        r = subprocess.run([str(VIBE), str(pdf), '1000', str(prefijo), '2'],
                           capture_output=True, text=True, env=entorno, timeout=20)
        self.assertNotEqual(r.returncode, 0)
        eventos = [json.loads(l) for l in r.stdout.splitlines() if l.strip()]
        abrir = next(e for e in eventos if e.get('paso') == 'abrir')
        self.assertEqual(abrir['paginas'], 2)
        error = next(e for e in eventos if e.get('paso') == 'pagina')
        self.assertEqual(error['n'], 2)
        self.assertIn('error', error)
        self.assertIn('Overly large image', error['error'])
        self.assertFalse(Path(f'{prefijo}_p2.ppm').exists())


if __name__ == '__main__':
    unittest.main()
