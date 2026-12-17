#!/usr/bin/env python3
"""Interfaz web mínima de vibe-pdf: el mejor peor lector de PDFs del mundo.

Solo biblioteca estándar. Levanta un servidor local y dibuja las páginas con el
adaptador `lectores/bin/vibepdf` en modo aburrido interno (una baldosa de 2000 px
y un solo peón); el adaptador de la arena es el que reparte las 62.500 baldosas.

    python3 medir/adaptadores/vibepdf/web.py [--puerto 8097] [PDF]

Sin PDF crea uno de demostración de 24 páginas en un directorio temporal.
"""
import argparse
import base64
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse
import zlib

AQUI = Path(__file__).resolve().parent
RAIZ = AQUI.parents[2]
BIN_POR_DEFECTO = RAIZ / 'lectores' / 'bin' / 'vibepdf'
LADO = 1000
DEMO_PAGINAS = 24


# --------------------------------------------------------------------------- PDF de demostración

def _rgb(hexa):
    hexa = hexa.lstrip('#')
    return tuple(int(hexa[i:i + 2], 16) / 255.0 for i in (0, 2, 4))


def _color(hexa, op='rg'):
    r, g, b = _rgb(hexa)
    return f'{r:.4f} {g:.4f} {b:.4f} {op}'


def _circulo(cx, cy, r):
    k = 0.5522847498307936 * r
    return (f'{cx + r:.2f} {cy:.2f} m '
            f'{cx + r:.2f} {cy + k:.2f} {cx + k:.2f} {cy + r:.2f} {cx:.2f} {cy + r:.2f} c '
            f'{cx - k:.2f} {cy + r:.2f} {cx - r:.2f} {cy + k:.2f} {cx - r:.2f} {cy:.2f} c '
            f'{cx - r:.2f} {cy - k:.2f} {cx - k:.2f} {cy - r:.2f} {cx:.2f} {cy - r:.2f} c '
            f'{cx + k:.2f} {cy - r:.2f} {cx + r:.2f} {cy - k:.2f} {cx + r:.2f} {cy:.2f} c h')


PALETA = [
    ('#4f46e5', '#c7d2fe', '#c8ff4d'),
    ('#db2777', '#fbcfe8', '#fde047'),
    ('#0f766e', '#99f6e4', '#fda4af'),
    ('#c2410c', '#fed7aa', '#a7f3d0'),
    ('#6d28d9', '#ddd6fe', '#f9a8d4'),
    ('#1d4ed8', '#bfdbfe', '#fde68a'),
    ('#b91c1c', '#fecaca', '#93c5fd'),
    ('#15803d', '#bbf7d0', '#fef08a'),
]


def _pagina_demo(i):
    fondo, suave, chispa = PALETA[(i - 1) % len(PALETA)]
    ops = [
        _color(fondo) + ' 0 0 800 600 re f',
        # Círculo decorativo gigante arriba a la derecha.
        _color(suave, 'RG') + f' 34 w {_circulo(665, 425, 165)} S',
        _color(chispa) + f' {_circulo(690, 170, 58)} f',
        # Barra torcida de fondo.
        _color(chispa) + ' q 0.94 0.34 -0.34 0.94 505 35 cm 0 0 360 26 re f Q',
        # Tarjeta clara.
        _color('#f8f5ef') + ' 54 82 692 432 re f',
        _color(fondo) + ' 54 514 692 16 re f',
        _color(fondo) + ' 54 98 16 416 re f',
        # Rótulo, palabra y número.
        _color('#4b5563') + ' BT /F1 20 Tf 96 482 Td (VIBE-PDF / LECTOR EN PRACTICAS) Tj ET',
        _color('#111827') + ' BT /F1 34 Tf 96 420 Td (PAGINA) Tj ET',
        _color(fondo) + f' BT /F1 220 Tf 90 200 Td ({i}) Tj ET',
        # Frasecitas.
        _color('#1f2937') + ' BT /F2 20 Tf 96 158 Td (Boton Siguiente: nunca sabes que te espera en la siguiente pagina.) Tj ET',
        _color('#4b5563') + ' BT /F2 18 Tf 96 128 Td (Activa "Modo aburrido" para leer de verdad.) Tj ET',
        # Pie.
        '1 1 1 rg BT /F2 17 Tf 56 44 Td (vibe-pdf - el mejor peor lector de PDFs del mundo) Tj ET',
    ]
    return '\n'.join(ops).encode('latin-1')


def crear_pdf_demo(ruta, paginas=DEMO_PAGINAS):
    """Escribe un PDF válido de varias páginas sin dependencias externas."""
    n = paginas
    objetos = {}
    objetos[1] = b'<< /Type /Catalog /Pages 2 0 R >>'
    objetos[3] = b'<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >>'
    objetos[4] = b'<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>'
    hijos = []
    for i in range(1, n + 1):
        pagina = 2 * i + 3
        contenido = 2 * i + 4
        hijos.append(f'{pagina} 0 R')
        datos = _pagina_demo(i)
        objetos[pagina] = (
            f'<< /Type /Page /Parent 2 0 R /MediaBox [0 0 800 600] '
            f'/Resources << /Font << /F1 3 0 R /F2 4 0 R >> >> /Contents {contenido} 0 R >>'
        ).encode('ascii')
        objetos[contenido] = (
            f'<< /Length {len(datos)} >>\nstream\n'.encode('ascii') + datos + b'\nendstream'
        )
    objetos[2] = f'<< /Type /Pages /Kids [{" ".join(hijos)}] /Count {n} >>'.encode('ascii')

    total = max(objetos) + 1
    salida = bytearray(b'%PDF-1.4\n%\xe2\xe3\xcf\xd3\n')
    offsets = [0] * total
    for num in range(1, total):
        offsets[num] = len(salida)
        salida += f'{num} 0 obj\n'.encode('ascii') + objetos[num] + b'\nendobj\n'
    xref = len(salida)
    salida += f'xref\n0 {total}\n0000000000 65535 f \n'.encode('ascii')
    for num in range(1, total):
        salida += f'{offsets[num]:010d} 00000 n \n'.encode('ascii')
    salida += (
        f'trailer\n<< /Size {total} /Root 1 0 R >>\n'
        f'startxref\n{xref}\n%%EOF\n'
    ).encode('ascii')
    with open(ruta, 'wb') as f:
        f.write(salida)


# --------------------------------------------------------------------------- PPM -> PNG

def ppm_a_png(datos):
    """Convierte un PPM binario P6 a PNG usando solo zlib y struct."""
    pos = 0
    campos = []
    n = len(datos)
    while len(campos) < 4:
        while pos < n and datos[pos] in b' \t\r\n':
            pos += 1
        if pos < n and datos[pos] == ord('#'):
            while pos < n and datos[pos] != ord('\n'):
                pos += 1
            continue
        inicio = pos
        while pos < n and datos[pos] not in b' \t\r\n':
            pos += 1
        if inicio == pos:
            raise ValueError('cabecera PPM incompleta')
        campos.append(datos[inicio:pos])
    pos += 1
    if campos[0] != b'P6' or int(campos[3]) != 255:
        raise ValueError('solo se admite PPM P6 de 8 bits')
    w, h = int(campos[1]), int(campos[2])
    rgb = datos[pos:pos + w * h * 3]
    if len(rgb) != w * h * 3:
        raise ValueError('faltan píxeles en el PPM')
    crudo = b''.join(b'\x00' + rgb[fila * w * 3:(fila + 1) * w * 3] for fila in range(h))

    def trozo(tipo, cuerpo):
        return (struct.pack('>I', len(cuerpo)) + tipo + cuerpo
                + struct.pack('>I', zlib.crc32(tipo + cuerpo) & 0xffffffff))

    return (b'\x89PNG\r\n\x1a\n'
            + trozo(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
            + trozo(b'IDAT', zlib.compress(crudo, 6))
            + trozo(b'IEND', b'')), w, h


# --------------------------------------------------------------------------- render

class ErrorPagina(Exception):
    pass


class Visor:
    def __init__(self, pdf, binario, demo=False):
        self.pdf = str(pdf)
        self.binario = str(binario)
        self.demo = demo
        self.paginas = None
        self.cache = {}
        self.lock = threading.Lock()
        self.tmp = tempfile.mkdtemp(prefix='vibepdf-web-')

    def cerrar(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def abrir_info(self):
        """Garantiza que la página 1 está renderizada y devuelve el número de páginas."""
        error = None
        try:
            self.datos(1)
        except ErrorPagina as e:
            error = str(e)
        if self.paginas is None:
            raise ErrorPagina(error or 'el adaptador no ha dicho cuántas páginas tiene el PDF')
        return {'paginas': self.paginas, 'demo': self.demo,
                'titulo': Path(self.pdf).name, 'error_inicial': error}

    def datos(self, n):
        with self.lock:
            if n in self.cache:
                return self.cache[n]
            if not os.path.exists(self.binario):
                raise ErrorPagina(
                    f'no está {os.path.relpath(self.binario, RAIZ)}; ejecuta primero '
                    'python3 medir/arena.py compilar')
            if self.paginas is not None and not (1 <= n <= self.paginas):
                raise ErrorPagina(f'la página {n} no existe (hay {self.paginas})')
            prefijo = os.path.join(self.tmp, 'p')
            for sufijo in ('_p%d.ppm' % n,):
                ruta_vieja = prefijo + sufijo
                if os.path.exists(ruta_vieja):
                    os.remove(ruta_vieja)
            entorno = os.environ.copy()
            entorno['VIBEPDF_BALDOSA'] = '2000'
            entorno['VIBEPDF_TRABAJADORES'] = '1'
            cmd = [self.binario, self.pdf, str(LADO), prefijo, str(n)]
            t0 = time.monotonic()
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, env=entorno, timeout=180)
            except subprocess.TimeoutExpired:
                raise ErrorPagina('la página ha tardado más de 3 minutos; hasta para el modo '
                                  'aburrido es demasiado monstruo')
            except OSError as e:
                raise ErrorPagina(f'no se pudo lanzar el adaptador: {e}')
            real = time.monotonic() - t0
            eventos = []
            for linea in r.stdout.splitlines():
                try:
                    eventos.append(json.loads(linea))
                except json.JSONDecodeError:
                    pass
            abrir = next((e for e in eventos if e.get('paso') == 'abrir' and 'paginas' in e), None)
            if abrir:
                self.paginas = int(abrir['paginas'])
            error = next((e['error'] for e in eventos if 'error' in e), None)
            pagina = next((e for e in eventos if e.get('paso') == 'pagina' and e.get('n') == n), None)
            ruta_ppm = f'{prefijo}_p{n}.ppm'
            if r.returncode != 0 or error or pagina is None or not os.path.exists(ruta_ppm):
                if error is None:
                    error = (r.stderr.strip().splitlines()[-1:] or
                             [f'el adaptador terminó con código {r.returncode}'])[0]
                if os.path.exists(ruta_ppm):
                    os.remove(ruta_ppm)
                raise ErrorPagina(error)
            with open(ruta_ppm, 'rb') as f:
                datos_ppm = f.read()
            os.remove(ruta_ppm)
            png, w, h = ppm_a_png(datos_ppm)
            motor = next((e for e in eventos if e.get('paso') == 'motor'), {})
            res = {
                'n': int(pagina.get('n', n)),
                'paginas': self.paginas or n,
                'w': w, 'h': h,
                's': round(float(pagina.get('s', 0.0)), 4),
                'real': round(real, 4),
                'png': base64.b64encode(png).decode('ascii'),
                'motor': f"{motor.get('nombre', 'vibe-pdf')} {motor.get('version', '')}".strip(),
            }
            self.cache[n] = res
            return res


# --------------------------------------------------------------------------- HTTP

def hacer_handler(visor):
    class Handler(BaseHTTPRequestHandler):
        server_version = 'vibe-pdf/1.0'

        def log_message(self, fmt, *args):
            sys.stderr.write('[web] ' + (fmt % args) + '\n')

        def _enviar(self, codigo, cuerpo, tipo):
            self.send_response(codigo)
            self.send_header('Content-Type', tipo)
            self.send_header('Content-Length', str(len(cuerpo)))
            self.send_header('Cache-Control', 'no-store')
            self.end_headers()
            self.wfile.write(cuerpo)

        def _json(self, codigo, obj):
            self._enviar(codigo, json.dumps(obj, ensure_ascii=False).encode('utf-8'),
                         'application/json; charset=utf-8')

        def do_GET(self):
            url = urlparse(self.path)
            if url.path in ('/', '/index.html'):
                html = (AQUI / 'index.html').read_bytes()
                self._enviar(200, html, 'text/html; charset=utf-8')
                return
            if url.path == '/favicon.ico':
                self._enviar(204, b'', 'image/x-icon')
                return
            if url.path == '/api/info':
                try:
                    self._json(200, visor.abrir_info())
                except ErrorPagina as e:
                    self._json(500, {'error': str(e)})
                return
            if url.path == '/api/pagina':
                try:
                    n = int(parse_qs(url.query).get('n', ['1'])[0])
                except ValueError:
                    self._json(400, {'error': 'página inválida'})
                    return
                try:
                    self._json(200, visor.datos(n))
                except ErrorPagina as e:
                    self._json(422, {'error': str(e), 'paginas': visor.paginas})
                return
            self._json(404, {'error': 'no existe'})

    return Handler


def main():
    ap = argparse.ArgumentParser(description='Interfaz web de vibe-pdf')
    ap.add_argument('pdf', nargs='?', help='PDF a abrir; sin él se crea uno de demostración')
    ap.add_argument('--puerto', type=int, default=8097)
    ap.add_argument('--host', default='127.0.0.1')
    ap.add_argument('--binario', default=os.environ.get('VIBEPDF_BIN', str(BIN_POR_DEFECTO)))
    a = ap.parse_args()

    tmp_demo = None
    try:
        if a.pdf:
            pdf = Path(a.pdf).expanduser().resolve()
            if not pdf.exists():
                raise SystemExit(f'no existe el PDF: {pdf}')
            demo = False
        else:
            tmp_demo = tempfile.mkdtemp(prefix='vibepdf-demo-')
            pdf = Path(tmp_demo) / 'vibepdf_demo.pdf'
            crear_pdf_demo(pdf)
            demo = True
        visor = Visor(pdf, a.binario, demo=demo)
        servidor = ThreadingHTTPServer((a.host, a.puerto), hacer_handler(visor))
        print(f'vibe-pdf web: http://{a.host}:{servidor.server_address[1]}/', flush=True)
        if demo:
            print('PDF de demostración de 24 páginas creado en un directorio temporal.', flush=True)
        try:
            servidor.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            servidor.server_close()
            visor.cerrar()
    finally:
        if tmp_demo:
            shutil.rmtree(tmp_demo, ignore_errors=True)


if __name__ == '__main__':
    main()
