#!/usr/bin/env python3
"""La arena: enfrenta lectores de PDF a los monstruos y publica los resultados en una web (docs/).

    python3 medir/arena.py compilar                 # compila los adaptadores en lectores/bin
    python3 medir/arena.py medir [--lectores ...] [--pdfs ...] [--limite 300]
    python3 medir/arena.py ronda                    # PDFs con semilla nueva, medir todo, web, README y hoja (~4 h)
    python3 medir/arena.py web                      # datos e imágenes de la web de resultados (docs/)
    python3 medir/arena.py tabla                    # regenera el resumen del README
    python3 medir/arena.py hoja                     # hoja de miniaturas en medir/hoja.png, para revisarlas a ojo

Cada prueba es una sesión: un proceso nuevo del lector abre el PDF y dibuja una página con el lado mayor
a 1000 px. El adaptador del lector (medir/adaptadores/) informa del tiempo de cada paso; el orquestador mide
la CPU y la memoria máxima del proceso con wait4 y lo corta si pasa del límite, conservando los pasos que
llegaron a terminar.

Los PDFs tienen que llevar semilla: generar.py los escribe cada vez de otra forma, con el mismo dibujo, para que
no sirva de nada reconocer cómo están escritos. La semilla se guarda con cada resultado, y la web solo usa
la última de cada lector: los resultados de rondas distintas no se mezclan.

Los resultados se añaden a medir/resultados.jsonl (cuenta el último de cada prueba). Las imágenes van a
out/medidas/. "Termina bien" no es "dibuja bien": las páginas de un solo color se marcan solas, y los dibujos
incompletos o erróneos que se ven a ojo se anotan en medir/veredictos.json.
"""
import argparse
import ctypes
import datetime
import glob
import html
import json
import os
import random
import re
import shlex
import shutil
import signal
import subprocess
import sys
import threading
import time

import numpy as np

RAIZ = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MEDIR = os.path.join(RAIZ, 'medir')
ADAPT = os.path.join(MEDIR, 'adaptadores')
LECT = os.path.join(RAIZ, 'lectores')
BIN = os.path.join(LECT, 'bin')
PDFS_DIR = os.path.join(RAIZ, 'out')
IMAGENES = os.path.join(RAIZ, 'out', 'medidas')
RESULTADOS = os.path.join(MEDIR, 'resultados.jsonl')
VEREDICTOS = os.path.join(MEDIR, 'veredictos.json')
HOJA = os.path.join(MEDIR, 'hoja.png')
README = os.path.join(RAIZ, 'README.md')
LADO = 1000
MEMORIA_GB = 24  # si un lector pasa de aquí se corta, para no tumbar la máquina

PDFS = ['fractal', 'gigapixel', 'abismo', 'malla', 'infinito', 'babel', 'oraculo', 'firmamento', 'enigma', 'guiones',
        'ovillo', 'cebolla']
# Una página "aleatoria" del infinito, fija para que las mediciones se puedan repetir.
PAGINA_ALEATORIA = random.Random('pdf-arena').randrange(2, 1_000_000)
PAGINA_HONDA = 999_999

# (pdf, sesión, páginas). Cada sesión es un proceso nuevo, con su propio límite de tiempo.
SESIONES = [(pdf, 'portada', [1]) for pdf in PDFS] + [
    ('infinito', 'aleatoria', [PAGINA_ALEATORIA]),
    ('infinito', 'honda', [PAGINA_HONDA]),
    ('babel', 'zoom', [2]),
]


def primero(patron):
    r = sorted(glob.glob(os.path.join(LECT, patron)))
    return r[-1] if r else None


def gs_bin():
    return primero('ghostscript/ghostscript-*/bin/gs')


# Compilación de ONLYOFFICE Desktop Editors (10.0.0) cuyas librerías se usan, y etiqueta de su repositorio core
# de la que salen las cabeceras (commit 76af764).
ONLYOFFICE_VERSION = '10.0.0.169'

# Commit de Darkline que se compila (ver compilar); al subirlo, revisar otra vez su código.
DARKLINE_COMMIT = '68cc8303d2e0dd77fb2866a32f2da3a15361a488'

# Centollo PDF incluye su propio adaptador de la arena.
CENTOLLO_COMMIT = 'b5f715ca261912e042ddb2b2d1b2580345604845'
# Etiqueta de tinta que se compila (ver compilar).
TINTA_TAG = 'v0.2.0'


def cargo_bin():
    """Cargo de Rust instalado en lectores/rust (ver CLAUDE.md) o, si no, el del PATH."""
    return primero('rust/instalado/bin/cargo') or shutil.which('cargo')


def php_bin():
    """PHP compilado en lectores/php (ver CLAUDE.md) o, si no, el del PATH."""
    return primero('php/instalado/bin/php') or shutil.which('php')


def xpdf_dir():
    return primero('xpdf/xpdf-tools-mac-*/binARM')


# Orden de las filas en las tablas, con dónde se usa cada motor.
LECTORES = {
    'pdfium': 'Chrome, Edge',
    'mupdf': 'zathura',
    'asscii': 'MuPDF con dispositivo ASCII ANSI 256, hasta 80 × 40',
    'sumatrapdf': 'su motor, compilado en macOS',
    'pdfjs': 'Firefox; medido en Node',
    'pdfkit': 'Vista Previa, Safari',
    'poppler': 'Evince, Okular',
    'ghostscript': '',
    'xpdf': 'un proceso nuevo por paso',
    'puntillista': 'hecho a medida para la arena',
    'laminapdf': '',
    'kret-pdf-engine': '',
    'boquitapdf': '',
    'quijote': 'MuPDF más motores propios contra los molinos de viento',
    'sioyek': 'su motor, MuPDF 1.20.0, con sus pasos',
    'churro': 'PHP puro: ni una extensión de dibujo, solo zlib',
    'anacleto': 'motor propio, desde cero',
    'vibepdf': 'el mejor peor lector de PDFs del mundo',
    'pdfinitivo': 'motor propio en Rust',
    'darkline': 'su motor, hayro, en Rust',
    'onlyoffice': 'Desktop Editors y Docs',
    'galgo': 'motor propio en Rust, sin dependencias',
    'centollo': 'Rust con Hayro y Vello CPU modificados',
    'tinta': 'visor minimalista en Rust, sobre MuPDF',
}


# Usuario de GitHub de quien aportó el lector a la arena (la web lo enlaza junto al nombre); con '@'
# delante, su cuenta de X, para quien prefiere no dar su GitHub.
AUTORES = {
    'puntillista': 'felipebasurto',
    'laminapdf': 'NachE',
    'quijote': 'DVerdeV',
    'churro': 'williamgds',
    'kret-pdf-engine': 'no0bie',
    'anacleto': 'vgb95',
    'boquitapdf': 'AlekJulM',
    'vibepdf': 'vgb95',
    'pdfinitivo': 'WinixRunFun',
    'galgo': 's-counago',
    'centollo': 'kudedev',
    'asscii': '@LarryWalters_',
    'tinta': 'ivanheral',
}

# Lectores cuyas celdas de resultados se tapan con un emoji en la web y en la hoja (decisión del
# mantenedor). Los valores medidos siguen en resultados.jsonl y en el título de cada celda de la web.
EMOJI = {
    'vibepdf': '\N{PILE OF POO}',
}

# Lectores que no se miden porque el resultado se sabe de antemano (y medirlos ocupa la máquina una
# hora): `ronda` se los salta, y la web y la hoja los enseñan igual, con este nombre.
SIN_MEDIR = {
    'vibepdf': 'vibe-pdf 1.0',
}

def comando(lector, fichero, prefijo, paginas):
    """Línea de comandos del adaptador, o None si el lector no está instalado."""
    pags = [str(p) for p in paginas]
    if lector in ('pdfium', 'mupdf', 'asscii', 'sumatrapdf', 'poppler', 'pdfkit', 'puntillista', 'laminapdf',
                  'kret-pdf-engine', 'boquitapdf', 'quijote', 'sioyek', 'anacleto', 'vibepdf', 'pdfinitivo', 'darkline',
                  'onlyoffice', 'galgo', 'centollo'):
        exe = os.path.join(BIN, lector)
        return [exe, fichero, str(LADO), prefijo, *pags] if os.path.exists(exe) else None
    if lector == 'tinta':
        exe = os.path.join(BIN, 'tinta')
        return [exe, '--arena', fichero, str(LADO), prefijo, *pags] if os.path.exists(exe) else None
    if lector == 'churro':
        php = php_bin()
        return [php, '-d', 'memory_limit=-1', '-d', 'opcache.enable_cli=1', '-d', 'opcache.jit=tracing',
                '-d', 'opcache.jit_buffer_size=128M', os.path.join(ADAPT, 'churro', 'churro.php'),
                fichero, str(LADO), prefijo, *pags] if php else None
    if lector == 'pdfjs':
        ok = os.path.exists(os.path.join(MEDIR, 'node_modules', 'pdfjs-dist')) and shutil.which('node')
        return ['node', '--max-old-space-size=16000', os.path.join(ADAPT, 'pdfjs.mjs'),
                fichero, str(LADO), prefijo, *pags] if ok else None
    if lector == 'ghostscript':
        gs = gs_bin()
        return [gs, '-q', '-dNOSAFER', '-dBATCH', '-dNOPAUSE', '-sDEVICE=ppmraw',
                '-dTextAlphaBits=4', '-dGraphicsAlphaBits=4', f'-g{LADO}x{LADO}', '-dPDFFitPage',
                f'-sFichero={fichero}', f'-sPrefijo={prefijo}', f'-sPaginas={" ".join(pags)}',
                os.path.join(ADAPT, 'ghostscript.ps')] if gs else None
    if lector == 'xpdf':
        d = xpdf_dir()
        return [sys.executable, '-I', os.path.join(ADAPT, 'xpdf.py'), d, fichero, str(LADO), prefijo, *pags] if d else None
    raise SystemExit(f'lector desconocido: {lector}')


# --------------------------------------------------------------------------------------------- compilar

def compilar(_args):
    os.makedirs(BIN, exist_ok=True)
    trabajos = []
    pdfium = os.path.join(LECT, 'pdfium')
    if os.path.exists(os.path.join(pdfium, 'include', 'fpdfview.h')):
        ver = dict(l.strip().split('=', 1) for l in open(os.path.join(pdfium, 'VERSION')) if '=' in l)
        trabajos.append(('pdfium', ['cc', '-O2', '-Wall', f'-DPDFIUM_VERSION="{ver.get("BUILD", "?")}"',
                                    '-I', ADAPT, '-I', os.path.join(pdfium, 'include'), os.path.join(ADAPT, 'pdfium.c'),
                                    '-L', os.path.join(pdfium, 'lib'), '-lpdfium',
                                    '-Wl,-rpath,' + os.path.join(pdfium, 'lib'), '-o', os.path.join(BIN, 'pdfium')]))
    mupdf = primero('mupdf/mupdf-*-source')
    asscii = sorted(glob.glob(os.path.join(ADAPT, 'asscii', '*.c')))
    if mupdf and os.path.exists(os.path.join(mupdf, 'build/release/libmupdf.a')):
        rel = os.path.join(mupdf, 'build/release')
        trabajos.append(('asscii', ['cc', '-std=c11', '-O2', '-Wall', '-I', os.path.join(mupdf, 'include'),
                                    *asscii, os.path.join(rel, 'libmupdf.a'), os.path.join(rel, 'libmupdf-third.a'),
                                    '-lm', '-o', os.path.join(BIN, 'asscii')]))
        trabajos.append(('mupdf', ['cc', '-O2', '-Wall', '-I', ADAPT, '-I', os.path.join(mupdf, 'include'),
                                   os.path.join(ADAPT, 'mupdf.c'), os.path.join(rel, 'libmupdf.a'),
                                   os.path.join(rel, 'libmupdf-third.a'), '-lm', '-o', os.path.join(BIN, 'mupdf')]))
        fuentes = sorted(glob.glob(os.path.join(ADAPT, 'puntillista', '*.c')))
        trabajos.append(('puntillista', ['cc', '-std=c11', '-O3', '-Wall', '-Wextra',
                                         '-I', os.path.join(mupdf, 'include'), *fuentes,
                                         os.path.join(rel, 'libmupdf.a'), '-lz',
                                         os.path.join(rel, 'libmupdf-third.a'), '-lm',
                                         '-o', os.path.join(BIN, 'puntillista')]))
        # vibe-pdf: un proceso por baldosa de 4x4 píxeles; ver adaptadores/vibepdf/README.md.
        trabajos.append(('vibepdf', ['cc', '-O2', '-Wall', '-I', ADAPT,
                                     '-I', os.path.join(mupdf, 'include'),
                                     os.path.join(ADAPT, 'vibepdf', 'vibepdf.c'),
                                     os.path.join(rel, 'libmupdf.a'),
                                     os.path.join(rel, 'libmupdf-third.a'), '-lm',
                                     '-o', os.path.join(BIN, 'vibepdf')]))
    # Anacleto: motor propio en C11, sin MuPDF ni PDFium; el adaptador de la arena y todos los
    # módulos de src/ se enlazan juntos.
    fuentes = sorted(glob.glob(os.path.join(ADAPT, 'anacleto', 'src', '*.c')))
    trabajos.append(('anacleto', ['cc', '-std=c11', '-O3', '-Wall', '-Wextra', '-pthread',
                                  '-I', os.path.join(ADAPT, 'anacleto', 'include'),
                                  '-I', os.path.join(ADAPT, 'anacleto', 'src'),
                                  os.path.join(ADAPT, 'anacleto', 'anacleto.c'), *fuentes,
                                  '-lm', '-o', os.path.join(BIN, 'anacleto')]))
    # El MuPDF modificado que va en el repositorio de SumatraPDF (la versión sale del nombre de la carpeta).
    sumatra = primero('sumatrapdf/sumatrapdf-*')
    rel = os.path.join(LECT, 'sumatrapdf', 'motor', 'build/release')
    if sumatra and os.path.exists(os.path.join(rel, 'libmupdf.a')):
        ver = os.path.basename(sumatra).split('-', 1)[1]
        trabajos.append(('sumatrapdf', ['cc', '-O2', '-Wall', f'-DSUMATRA_VERSION="{ver}"', '-I', ADAPT,
                                        '-I', os.path.join(LECT, 'sumatrapdf', 'motor', 'include'),
                                        os.path.join(ADAPT, 'sumatrapdf.c'), os.path.join(rel, 'libmupdf.a'),
                                        os.path.join(rel, 'libmupdf-third.a'), '-lm',
                                        '-o', os.path.join(BIN, 'sumatrapdf')]))
    # Sioyek: su versión publicada usa MuPDF 1.20.0, compilado en lectores/sioyek.
    sioyek = primero('sioyek/mupdf-*-source')
    if sioyek and os.path.exists(os.path.join(sioyek, 'build/release/libmupdf.a')):
        rel = os.path.join(sioyek, 'build/release')
        trabajos.append(('sioyek', ['cc', '-O2', '-Wall', '-DSIOYEK_VERSION="2.0.0"', '-I', ADAPT,
                                    '-I', os.path.join(sioyek, 'include'), os.path.join(ADAPT, 'sioyek.c'),
                                    os.path.join(rel, 'libmupdf.a'), os.path.join(rel, 'libmupdf-third.a'), '-lm',
                                    '-o', os.path.join(BIN, 'sioyek')]))
    pc = shutil.which('pkg-config') and subprocess.run(
        ['pkg-config', '--cflags', '--libs', 'poppler-cpp'], capture_output=True, text=True)
    if pc and pc.returncode == 0:
        trabajos.append(('poppler', ['c++', '-O2', '-std=c++17', '-I', ADAPT, os.path.join(ADAPT, 'poppler.cpp'),
                                     *pc.stdout.split(), '-o', os.path.join(BIN, 'poppler')]))
    # ONLYOFFICE: librerías oficiales de su paquete para Mac y cabeceras de su repositorio core, en
    # lectores/onlyoffice (ver CLAUDE.md). Compilación ONLYOFFICE_VERSION.
    oo = os.path.join(LECT, 'onlyoffice')
    if os.path.exists(os.path.join(oo, 'frameworks', 'PdfFile.framework')):
        fw = os.path.join(oo, 'frameworks')
        trabajos.append(('onlyoffice', ['c++', '-O2', '-std=c++14', '-Wno-deprecated-register', '-D_MAC', '-DMAC',
                                        '-DLINUX', '-D_LINUX', '-DUNICODE', '-D_UNICODE',
                                        f'-DONLYOFFICE_VERSION="{ONLYOFFICE_VERSION}"', '-I', os.path.join(oo, 'core'),
                                        '-I', ADAPT, os.path.join(ADAPT, 'onlyoffice.cpp'), '-F', fw,
                                        '-framework', 'PdfFile', '-framework', 'graphics', '-framework', 'kernel',
                                        '-framework', 'UnicodeConverter', f'-Wl,-rpath,{fw}',
                                        '-o', os.path.join(BIN, 'onlyoffice')]))
    if shutil.which('swiftc'):
        trabajos.append(('pdfkit', ['swiftc', '-O', os.path.join(ADAPT, 'pdfkit.swift'), '-o', os.path.join(BIN, 'pdfkit')]))
    # LaminaPDF: CMake descarga el motor de su repositorio (versión fijada en adaptadores/laminapdf) y lo compila.
    # CMake del PATH o, si no hay, el binario oficial de Kitware descomprimido en lectores/cmake.
    cmake = shutil.which('cmake') or next(iter(glob.glob(os.path.join(LECT, 'cmake', '**', 'bin', 'cmake'),
                                                         recursive=True)), None)
    if cmake:
        dir_lamina = os.path.join(LECT, 'laminapdf')
        trabajos.append(('laminapdf', ['sh', '-c', ' '.join(shlex.quote(x) for x in [
            cmake, '-S', os.path.join(ADAPT, 'laminapdf'), '-B', dir_lamina, '-DCMAKE_BUILD_TYPE=Release',
            f'-DCMAKE_RUNTIME_OUTPUT_DIRECTORY={BIN}']) + ' && ' + ' '.join(shlex.quote(x) for x in [
            cmake, '--build', dir_lamina, '--parallel'])]))
        dir_kret = os.path.join(LECT, 'kret-pdf-engine')
        trabajos.append(('kret-pdf-engine', ['sh', '-c', ' '.join(shlex.quote(x) for x in [
            cmake, '-S', os.path.join(ADAPT, 'kret-pdf-engine'), '-B', dir_kret, '-DCMAKE_BUILD_TYPE=Release',
            f'-DCMAKE_RUNTIME_OUTPUT_DIRECTORY={BIN}']) + ' && ' + ' '.join(shlex.quote(x) for x in [
            cmake, '--build', dir_kret, '--parallel'])]))
        dir_boquita = os.path.join(LECT, 'boquitapdf')
        trabajos.append(('boquitapdf', ['sh', '-c', ' '.join(shlex.quote(x) for x in [
            cmake, '-S', os.path.join(ADAPT, 'boquitapdf'), '-B', dir_boquita, '-DCMAKE_BUILD_TYPE=Release',
            f'-DCMAKE_RUNTIME_OUTPUT_DIRECTORY={BIN}']) + ' && ' + ' '.join(shlex.quote(x) for x in [
            cmake, '--build', dir_boquita, '--parallel'])]))
        if mupdf and os.path.exists(os.path.join(mupdf, 'build/release/libmupdf.a')):
            dir_quijote = os.path.join(LECT, 'quijote')
            trabajos.append(('quijote', ['sh', '-c', ' '.join(shlex.quote(x) for x in [
                cmake, '-S', os.path.join(ADAPT, 'quijote'), '-B', dir_quijote, '-DCMAKE_BUILD_TYPE=Release',
                f'-DQUIJOTE_MUPDF_DIR={mupdf}',
                f'-DCMAKE_RUNTIME_OUTPUT_DIRECTORY={BIN}']) + ' && ' + ' '.join(shlex.quote(x) for x in [
                cmake, '--build', dir_quijote, '--parallel'])]))
    # PDFinitivo: Cargo descarga el motor de su repositorio, en la etiqueta fijada aquí, y lo compila.
    # Su caché (CARGO_HOME) va dentro de lectores/rust, no en ~/.cargo.
    cargo = cargo_bin()
    if cargo:
        dir_pdfinitivo = os.path.join(LECT, 'pdfinitivo')
        trabajos.append(('pdfinitivo', ['sh', '-c', ' '.join(shlex.quote(x) for x in [
            'env', f'CARGO_HOME={os.path.join(LECT, "rust", "cargo")}',
            f'RUSTC={os.path.join(os.path.dirname(cargo), "rustc")}', cargo, 'install',
            '--git', 'https://github.com/WinixRunFun/PDFinitivo.git', '--tag', 'v0.1.3',
            '--locked', '--force', '--root', dir_pdfinitivo, 'pdfinitivo-arena']) + ' && ' + ' '.join(
            shlex.quote(x) for x in ['cp', os.path.join(dir_pdfinitivo, 'bin', 'pdfinitivo-arena'),
                                     os.path.join(BIN, 'pdfinitivo')])]))
        # Darkline: su motor (el crate reader-core) se compila en una copia de su repositorio, en el
        # commit fijado aquí, con nuestro adaptador como ejemplo del crate: así usa su Cargo.lock y
        # los parches de sus dependencias (vendor/, [patch.crates-io] de su Cargo.toml).
        dir_darkline = os.path.join(LECT, 'darkline')
        fuente = os.path.join(dir_darkline, 'fuente')
        trabajos.append(('darkline', ['sh', '-c', ' && '.join(' '.join(shlex.quote(x) for x in c) for c in [
            ['rm', '-rf', fuente],
            ['git', 'clone', '-q', 'https://github.com/anomalyco/darkline.git', fuente],
            ['git', '-C', fuente, 'checkout', '-q', DARKLINE_COMMIT],
            ['mkdir', '-p', os.path.join(fuente, 'crates', 'core', 'examples')],
            ['cp', os.path.join(ADAPT, 'darkline', 'arena.rs'), os.path.join(fuente, 'crates', 'core', 'examples', 'arena.rs')],
            ['env', f'CARGO_HOME={os.path.join(LECT, "rust", "cargo")}', f'RUSTC={os.path.join(os.path.dirname(cargo), "rustc")}',
             f'CARGO_TARGET_DIR={os.path.join(dir_darkline, "target")}', f'DARKLINE_COMMIT={DARKLINE_COMMIT[:7]}',
             cargo, 'build', '--release', '--locked', '--manifest-path', os.path.join(fuente, 'Cargo.toml'),
             '-p', 'reader-core', '--example', 'arena'],
            ['cp', os.path.join(dir_darkline, 'target', 'release', 'examples', 'arena'), os.path.join(BIN, 'darkline')]])]))
        # Galgo, como PDFinitivo: Cargo lo descarga en la etiqueta fijada aquí; su binario `galgo` ya es el adaptador.
        dir_galgo = os.path.join(LECT, 'galgo')
        trabajos.append(('galgo', ['sh', '-c', ' '.join(shlex.quote(x) for x in [
            'env', f'CARGO_HOME={os.path.join(LECT, "rust", "cargo")}',
            f'RUSTC={os.path.join(os.path.dirname(cargo), "rustc")}', cargo, 'install',
            '--git', 'https://github.com/s-counago/galgo.git', '--tag', 'v0.1.0',
            '--locked', '--force', '--root', dir_galgo, '--bin', 'galgo', 'galgo']) + ' && ' + ' '.join(
            shlex.quote(x) for x in ['cp', os.path.join(dir_galgo, 'bin', 'galgo'), os.path.join(BIN, 'galgo')])]))
        # Centollo PDF: Cargo instala el adaptador y sus dependencias con el Cargo.lock del motor.
        dir_centollo = os.path.join(LECT, 'centollo')
        trabajos.append(('centollo', ['sh', '-c', shlex.join([
            'env', f'CARGO_HOME={os.path.join(LECT, "rust", "cargo")}',
            f'RUSTC={os.path.join(os.path.dirname(cargo), "rustc")}', cargo, 'install',
            '--git', 'https://github.com/kudedev/centollo-pdf.git', '--rev', CENTOLLO_COMMIT,
            '--locked', '--force', '--root', dir_centollo, '--bin', 'centollo-arena', 'centollo-pdf']) + ' && ' +
            shlex.join(['cp', os.path.join(dir_centollo, 'bin', 'centollo-arena'), os.path.join(BIN, 'centollo')])]))
        # Tinta: visor minimalista en Rust sobre MuPDF; su binario trae el modo arena (`tinta --arena`),
        # así que el adaptador es él mismo.
        dir_tinta = os.path.join(LECT, 'tinta')
        trabajos.append(('tinta', ['sh', '-c', ' '.join(shlex.quote(x) for x in [
            'env', f'CARGO_HOME={os.path.join(LECT, "rust", "cargo")}',
            f'RUSTC={os.path.join(os.path.dirname(cargo), "rustc")}', cargo, 'install',
            '--git', 'https://github.com/ivanheral/tinta.git', '--tag', TINTA_TAG,
            '--locked', '--force', '--root', dir_tinta, 'tinta']) + ' && ' + ' '.join(
            shlex.quote(x) for x in ['cp', os.path.join(dir_tinta, 'bin', 'tinta'), os.path.join(BIN, 'tinta')])]))
    for nombre, cmd in trabajos:
        r = subprocess.run(cmd, capture_output=True, text=True)
        print(f'{nombre}: {"ok" if r.returncode == 0 else "ERROR"}')
        if r.returncode != 0:
            print(r.stderr)
    for lector in LECTORES:
        print(f'  {lector:12} {"disponible" if comando(lector, "x", "x", [1]) else "NO disponible"}')


# --------------------------------------------------------------------------------------------- medir

def limpiar(texto):
    """Quita las rutas locales (nombre de usuario incluido) de lo que se guarda en el repo."""
    texto = texto.replace(RAIZ, '.')
    return texto.replace(os.path.expanduser('~'), '~')


def leer_ppm(ruta):
    with open(ruta, 'rb') as f:
        datos = f.read()
    campos, pos = [], 0
    while len(campos) < 4:
        m = re.compile(rb'\s*(#[^\n]*\n\s*)*(\S+)').match(datos, pos)
        campos.append(m.group(2))
        pos = m.end()
    w, h = int(campos[1]), int(campos[2])
    return np.frombuffer(datos, np.uint8, w * h * 3, pos + 1).reshape(h, w, 3)


def maquina():
    def sysctl(k):
        return subprocess.run(['sysctl', '-n', k], capture_output=True, text=True).stdout.strip()
    try:
        return f'{sysctl("machdep.cpu.brand_string")}, {int(sysctl("hw.memsize")) // 2**30} GB'
    except ValueError:
        return '?'


def huella_grupo(pgid):
    """Memoria (bytes) de un grupo de procesos en macOS, contando la comprimida y la paginada a disco."""
    if sys.platform != 'darwin':
        return 0
    libproc = ctypes.CDLL('/usr/lib/libproc.dylib')
    pids = (ctypes.c_int * 256)()
    n = libproc.proc_listpids(2, pgid, pids, ctypes.sizeof(pids)) // 4  # 2 = PROC_PGRP_ONLY
    total = 0
    for pid in pids[:max(n, 0)]:
        info = (ctypes.c_uint64 * 64)()  # rusage_info_v0: uuid (2 palabras) y contadores; [9] = ri_phys_footprint
        if pid and libproc.proc_pid_rusage(pid, 0, ctypes.byref(info)) == 0:
            total += info[9]
    return total


def semilla_de(pdf):
    """La semilla con la que generar.py escribió el PDF, o None."""
    ruta = os.path.join(PDFS_DIR, f'singularidad_{pdf}.pdf')
    if not os.path.exists(ruta):
        raise SystemExit(f'falta {os.path.relpath(ruta, RAIZ)}: python3 generar.py todos')
    with open(ruta, 'rb') as f:
        m = re.search(rb'^%semilla (\d+)$', f.read(200), re.M)
    return int(m.group(1)) if m else None


def sesion(lector, pdf, nombre, paginas, limite):
    fichero = os.path.join(PDFS_DIR, f'singularidad_{pdf}.pdf')
    prefijo = os.path.join(IMAGENES, f'{lector}_{pdf}')
    cmd = comando(lector, fichero, prefijo, paginas)
    if cmd is None:
        return None
    for p in paginas:  # que no quede una imagen de una medición anterior
        if os.path.exists(f'{prefijo}_p{p}.ppm'):
            os.remove(f'{prefijo}_p{p}.ppm')
    log = f'{prefijo}_{nombre}.log'
    with open(log, 'w') as ferr:
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=ferr, cwd=MEDIR, start_new_session=True)
        pasos = []

        def leer():
            for linea in proc.stdout:
                try:
                    pasos.append(json.loads(linea))
                except json.JSONDecodeError:
                    pass
        lector_hilo = threading.Thread(target=leer)
        lector_hilo.start()
        cortado = threading.Event()

        def cortar():
            # Primero SIGTERM al adaptador, para que recoja a sus hijos (Xpdf) y su consumo cuente en wait4;
            # si a los 3 s sigue vivo, SIGKILL a todo el grupo.
            cortado.set()
            try:
                os.kill(proc.pid, signal.SIGTERM)
                for _ in range(30):
                    time.sleep(0.1)
                    if proc.returncode is not None:
                        return
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        reloj = threading.Timer(limite, cortar)
        sin_memoria = threading.Event()
        terminado = threading.Event()

        def vigilar():
            while not terminado.wait(0.25):
                if huella_grupo(proc.pid) > MEMORIA_GB * 2**30:
                    sin_memoria.set()
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    return
        threading.Thread(target=vigilar, daemon=True).start()
        t0 = time.perf_counter()
        reloj.start()
        _, estado_proc, uso = os.wait4(proc.pid, 0)
        real = time.perf_counter() - t0
        terminado.set()
        reloj.cancel()
        proc.returncode = os.waitstatus_to_exitcode(estado_proc)
        # Lo que quede del grupo (hijos de Churro, que reparte con fork) no debe seguir calculando, ni dejar
        # abierta la salida: el hilo lector esperaría para siempre.
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass
        lector_hilo.join()

    with open(log, errors='replace') as f:
        stderr = [limpiar(l.rstrip()) for l in f if l.strip()][-5:]
    motor = next((p for p in pasos if p.get('paso') == 'motor'), {})
    pasos = [p for p in pasos if p.get('paso') != 'motor']
    for p in pasos:
        if 'error' in p:
            p['error'] = limpiar(p['error'])
        ruta = f'{prefijo}_p{p.get("n")}.ppm'
        if p.get('paso') == 'pagina' and 's' in p and os.path.exists(ruta):
            img = leer_ppm(ruta)
            if (img == img[0, 0]).all():
                p['uniforme'] = True
    codigo = proc.returncode
    if sin_memoria.is_set():
        estado = 'memoria'
    elif cortado.is_set():
        estado = 'limite'
    elif codigo != 0 or any('error' in p for p in pasos):
        estado = 'error'
    else:
        estado = 'ok'
    return {
        'fecha': datetime.datetime.now().isoformat(timespec='seconds'),
        'maquina': maquina(), 'semilla': semilla_de(pdf), 'lector': lector, 'pdf': pdf, 'sesion': nombre, 'paginas': paginas,
        'lado': LADO, 'limite': limite, 'estado': estado, 'codigo': codigo,
        'senal': signal.Signals(-codigo).name if codigo < 0 and estado == 'error' else None,
        'real': round(real, 3), 'cpu': round(uso.ru_utime + uso.ru_stime, 3),
        'rss_mb': round(uso.ru_maxrss / 2**20, 1),  # en macOS, ru_maxrss va en bytes
        'motor': {k: v for k, v in motor.items() if k != 'paso'}, 'pasos': pasos, 'stderr': stderr,
    }


def medir(args):
    os.makedirs(IMAGENES, exist_ok=True)
    semillas = {semilla_de(pdf) for pdf in args.pdfs}
    if None in semillas or len(semillas) > 1:
        raise SystemExit('los PDFs tienen que salir todos de la misma semilla: python3 generar.py todos')
    for lector in args.lectores:
        for pdf, nombre, paginas in SESIONES:
            if pdf not in args.pdfs or (args.sesiones and nombre not in args.sesiones):
                continue
            r = sesion(lector, pdf, nombre, paginas, args.limite)
            if r is None:
                print(f'{lector}: no disponible (python3 medir/arena.py compilar)', file=sys.stderr)
                break
            with open(RESULTADOS, 'a') as f:
                f.write(json.dumps(r, ensure_ascii=False) + '\n')
            pasos = ' '.join(f'{p["paso"]}{p.get("n", "")}=' + (f'{p["s"]:.2f}s' if 's' in p else 'ERROR')
                             + (' UNIFORME' if p.get('uniforme') else '') for p in r['pasos'])
            print(f'{lector:12} {pdf:10} {nombre:10} {r["estado"]:7} {r["real"]:8.2f}s cpu {r["cpu"]:8.2f}s '
                  f'{r["rss_mb"]:9.0f} MB  {pasos}', flush=True)


# --------------------------------------------------------------------------------------------- tabla

INICIO, FIN = '<!-- arena:inicio -->', '<!-- arena:fin -->'
DOCS = os.path.join(RAIZ, 'docs')
REPO = 'https://github.com/devruso-php-caca/pdf-arena'
WEB = 'https://devruso-php-caca.github.io/pdf-arena/'

# Lo que ataca cada monstruo, para la web (el README tiene su propia tabla).
MONSTRUOS = {
    'fractal': '11 niveles de Form XObjects anidados: 48,8 millones de rosetas, 29.000 millones de curvas Bézier y '
               '12 millones de grupos de transparencia, con modos de fusión, máscaras suaves y un sombreado con '
               'función PostScript que se evalúa por píxel.',
    'gigapixel': 'Una imagen RGB de 46.341 × 46.341 px: más de 2^31 píxeles (desborda contadores de 32 bits), '
                 '6 GB sin comprimir.',
    'abismo': 'Una página de 381 km × 381 km (`/UserUnit 75000`, el máximo de la especificación). Plano urbano en '
              'quadtree con detalle a todos los niveles de zoom: 1,4 millones de manzanas en un único path, 1 millón '
              'de edificios y 1,4 millones de rótulos. Una cadena de zoom baja hasta celdas de ~0,1 mm, donde la '
              'precisión float32 deja de servir.',
    'malla': '36 millones de triángulos en dos sombreados de malla de Gouraud plegados sobre sí mismos; uno sirve '
             'además de máscara de luminancia del otro.',
    'infinito': '1.000.000 de páginas en un laberinto: árbol de páginas de 1.000.000 de niveles de profundidad, '
                'diccionarios comprimidos en object streams repartidos al azar, `/MediaBox`, `/Rotate` y '
                '`/Resources` heredados de nodos lejanos, un fractal distinto en cada página, tamaños de 30 × 30 pt '
                'a 381 km y 1.000.000 de marcadores.',
    'babel': 'Patrones de mosaico dentro de patrones de mosaico, 42 niveles: 10^84 celdas, más que átomos hay en el '
             'universo observable. Las últimas son más pequeñas que la longitud de Planck. Cada nivel usa dos '
             'patrones del siguiente, así que dibujar una sola celda de cada uno tampoco te salva: son 2^42 caminos.',
    'oraculo': 'Un conjunto de Mandelbrot que calcula el propio PDF: una función PostScript sin bucles, con 10.000 '
               'iteraciones desenrolladas (más de 410.000 operadores), que se evalúa en cada píxel y otra vez con '
               'cada zoom.',
    'firmamento': 'El oráculo encuadrado en su cardioide, con una retícula de trampas diminutas que solo se activan '
                  'pasadas 400 iteraciones: la órbita que cae en una sale de color. Dentro del negro aparece un cielo '
                  'de estrellas de uno o dos píxeles. Quien rellene un bloque porque todo su borde llega al tope de '
                  'iteraciones, en vez de calcular cada píxel, se queda sin estrellas.',
    'enigma': 'Cada píxel cifra sus coordenadas con 100.000 rondas de una red de Feistel, con una clave distinta en '
              'cada ronda: (x, y) → (y, (x + y² + k) mod 4093). Solo enteros por debajo de 2^24, así que la respuesta es '
              'exacta incluso en float32. No hay ciclos que detectar, ni bloques repetidos que enrollar, ni parecido '
              'entre vecinos que interpolar: el dibujo es ruido, y hay que calcularlo entero. Un solo error en una '
              'ronda y el píxel sale de otro color.',
    'guiones': '999 líneas discontinuas con guiones de una millonésima de punto: 10^13 guiones. La proporción de '
               'guion y hueco cambia de una línea a otra y forma un dibujo; quien pinte la línea continua lo pierde.',
    'ovillo': 'Un único path relleno con 1.000.002 aristas que cruzan la página de lado a lado y se cortan entre '
              'sí: 333.334 agujas mucho más finas que un píxel.',
    'cebolla': '100.000 recortes circulares seguidos, sin `q` ni `Q` entre ellos: el recorte es la intersección de '
               'todos los anteriores. Después de cada uno se pinta la página entera de otro color, que solo cae en lo '
               'que queda. Quien guarde una máscara por recorte necesita terabytes; quien los vuelva a intersecar todos '
               'para cada relleno, 10^10 pruebas.',
}

SESION_TEXTO = {
    'portada': ('Página 1', 'Abrir el documento y dibujar la página 1.'),
    'aleatoria': (f'Página {PAGINA_ALEATORIA:,}'.replace(',', '.'),
                  'Abrir el documento y saltar directamente a una página lejana, sacada al azar una vez, sin pasar '
                  'por la primera.'),
    'honda': (f'Página {PAGINA_HONDA:,}'.replace(',', '.'),
              'Abrir el documento y saltar directamente a la página que está en lo más hondo del árbol de páginas.'),
    'zoom': ('Página 2 (× 10^20)', 'La página 2 es la primera ampliada 10^20 veces sobre su centro.'),
}

TEXTO_LECTORES = """\
**Para repetir las mediciones:**

1. `python3 generar.py todos --semilla {semilla}` escribe los PDFs de esta ronda.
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
"""

TEXTO_HOJA = (
    'Terminar sin error no es dibujar bien. Cada miniatura es lo que devolvió el lector: las marcadas en rojo son '
    'los N/A, y donde no hay imagen se indica por qué. La primera fila es la respuesta correcta de los PDFs en los '
    'que se puede calcular sin ningún lector (`medir/referencia.py`).\n\n'
    '![Miniaturas de cada lector en cada prueba](medir/hoja.png)\n'
)


def ultimos():
    """El último resultado de cada prueba, solo con la última semilla de cada lector."""
    if not os.path.exists(RESULTADOS):
        return {}
    filas = [r for r in map(json.loads, open(RESULTADOS)) if r.get('semilla') is not None]
    semilla = {r['lector']: r['semilla'] for r in filas}
    return {(r['lector'], r['pdf'], r['sesion']): r for r in filas if r['semilla'] == semilla[r['lector']]}


def fmt_s(s):
    if s < 0.001:
        return '< 1 ms'
    if s < 1:
        return f'{s * 1000:.0f} ms'
    if s < 59.95:
        return f'{s:.1f} s'.replace('.', ',')
    m, s = divmod(round(s), 60)
    return f'{m} min {s} s'


def fmt_lim(r):
    lim = r['limite']
    return f'> {lim / 60:g} min' if lim % 60 == 0 else f'> {lim:g} s'


def fin_anormal(r):
    if r['estado'] == 'memoria':
        return f'Pasa de {MEMORIA_GB} GB de memoria y se corta'
    if r['senal']:
        return f'El proceso muere con {r["senal"]}'
    ultimo = r['stderr'][-1] if r['stderr'] else ''
    return ultimo or f'Termina con código {r["codigo"]}'


def unir(veredicto, motivo):
    """Veredicto anotado a mano + mensaje del lector, como una sola explicación."""
    if not veredicto:
        return motivo
    return f'{veredicto}. {motivo[:1].upper()}{motivo[1:]}'


def valor_paso(r, veredictos, paso, n=None):
    """(clase, segundos, motivo) de un paso de la sesión r.

    clase: 'ok'; 'na' si falla o dibuja mal (motivo dice por qué; segundos, si llegó a terminar); 'limite' si no
    le dio tiempo; None si no se ha medido.
    """
    if r is None:
        return None, None, None
    v = veredictos.get(f'{r["lector"]}:{r["pdf"]}:{n}') if paso == 'pagina' else None
    ev = next((p for p in r['pasos'] if p['paso'] == paso and (n is None or p.get('n') == n)), None)
    if ev is None:
        if r['estado'] == 'limite':
            return 'limite', None, None
        previo = next((p for p in r['pasos'] if 'error' in p), None)
        return 'na', None, unir(v, previo['error'] if previo else fin_anormal(r))
    if 'error' in ev:
        return 'na', None, unir(v, ev['error'])
    if v:
        return 'na', ev['s'], v
    if ev.get('uniforme'):
        aviso = next((l for l in reversed(r['stderr']) if l), '')
        return 'na', ev['s'], 'Página en blanco' + (f'. Avisa: {aviso}' if aviso else '')
    return 'ok', ev['s'], None


def nombre_motor(reg, lector):
    m = next((r['motor'] for k, r in reg.items() if k[0] == lector and r['motor'].get('nombre')), {})
    version = re.sub(r'^macOS Version (\S+).*', r'macOS \1', m.get('version', ''))
    if not m and lector in SIN_MEDIR:
        return SIN_MEDIR[lector]
    return f'{m.get("nombre", lector)} {version}'.strip()


def cargar_veredictos():
    v = json.load(open(VEREDICTOS)) if os.path.exists(VEREDICTOS) else {}
    return {k: t for k, t in v.items() if not k.startswith('_')}


def lectores_medidos(reg):
    return [l for l in LECTORES if any(k[0] == l for k in reg)]


def lectores_a_mostrar(reg):
    """Los medidos y, en su sitio, los de SIN_MEDIR."""
    medidos = lectores_medidos(reg)
    return [l for l in LECTORES if l in medidos or l in SIN_MEDIR]


def semilla_comun(reg):
    """La semilla de la ronda (la de la mayoría de lectores) y la de cada lector."""
    semillas = {l: next(r['semilla'] for k, r in reg.items() if k[0] == l) for l in lectores_medidos(reg)}
    comun = max(set(semillas.values()), key=list(semillas.values()).count)
    return comun, semillas


def resumen_readme(reg):
    r0 = next(iter(reg.values()))
    comun, semillas = semilla_comun(reg)
    otras = ', '.join(f'{nombre_motor(reg, l)}, {s}' for l, s in semillas.items() if s != comun)
    partes = [
        f'**Los resultados, prueba a prueba y con filtro de lectores, están en [la web de la arena]({WEB}).**',
        f'Última ronda: {len(semillas)} lectores en un {r0["maquina"]}, con la semilla `{comun}`'
        + (f' (medidos aparte: {otras})' if otras else '')
        + f'. Cada prueba arranca el lector en un proceso nuevo, abre el PDF y dibuja una página con el lado mayor a '
          f'{r0["lado"]} px; se corta a los {fmt_lim(r0)[2:]} o si pasa de {MEMORIA_GB} GB de memoria.',
    ]
    if os.path.exists(HOJA):
        partes.append(TEXTO_HOJA)
    partes.append(TEXTO_LECTORES.format(semilla=comun))
    return '\n\n'.join(p.strip() for p in partes)


def tabla_cmd(_args):
    reg = ultimos()
    if not reg:
        raise SystemExit('no hay resultados: python3 medir/arena.py medir')
    texto = open(README).read()
    if INICIO not in texto:
        raise SystemExit(f'el README no tiene los marcadores {INICIO} / {FIN}')
    a, resto = texto.split(INICIO, 1)
    _, b = resto.split(FIN, 1)
    open(README, 'w').write(f'{a}{INICIO}\n{resumen_readme(reg)}\n{FIN}{b}')
    print('README actualizado')


# --------------------------------------------------------------------------------------------- web

def md_html(texto):
    """El poco Markdown de estos textos (código, enlaces, negrita) a HTML. Los enlaces relativos, al repo."""
    t = html.escape(texto, quote=False)
    t = re.sub(r'`([^`]+)`', r'<code>\1</code>', t)
    t = re.sub(r'\*\*([^*]+)\*\*', r'<strong>\1</strong>', t)

    def enlace(m):
        url = m.group(2)
        if not re.match(r'https?://', url):
            url = f'{REPO}/blob/main/{url}'
        return f'<a href="{html.escape(url)}">{m.group(1)}</a>'
    return re.sub(r'\[([^\]]+)\]\(([^)\s]+)\)', enlace, t)


def md_bloques(texto):
    """Como md_html, pero con párrafos (separados por una línea en blanco) y listas (- o 1.)."""
    bloques = []
    for b in texto.strip().split('\n\n'):
        lineas = b.split('\n')
        if all(re.match(r'(- |\d+\. )', l) for l in lineas):
            tag = 'ol' if lineas[0][0].isdigit() else 'ul'
            prefijo = re.compile(r'^(- |\d+\. )')
            items = ''.join(f'<li>{md_html(prefijo.sub("", l))}</li>' for l in lineas)
            bloques.append(f'<{tag}>{items}</{tag}>')
        else:
            bloques.append(f'<p>{md_html(b)}</p>')
    return '\n'.join(bloques)


def miniatura(origen, destino, Image):
    """Imagen de out/medidas a WebP de 480 px como mucho, en docs/; devuelve la ruta relativa a docs/."""
    im = Image.fromarray(leer_ppm(origen))
    im.thumbnail((480, 480), Image.Resampling.LANCZOS)
    im.save(os.path.join(DOCS, destino), 'WEBP', quality=82, method=6)
    return destino


def web(_args):
    """Datos e imágenes de la web de resultados (docs/datos.js, docs/img/).

    La página en sí (index.html, visor.css y visor.js) está escrita a mano y no cambia de una ronda a otra.
    datos.js es JavaScript y no JSON para que la página funcione también abierta desde el disco (file://).
    """
    try:
        from PIL import Image
    except ImportError:
        raise SystemExit('la web necesita Pillow: pip install pillow')
    reg = ultimos()
    if not reg:
        raise SystemExit('no hay resultados: python3 medir/arena.py medir')
    if not glob.glob(os.path.join(IMAGENES, 'referencia_*.ppm')):
        print('aviso: faltan las respuestas correctas (python3 medir/referencia.py)', file=sys.stderr)
    veredictos = cargar_veredictos()
    os.makedirs(os.path.join(DOCS, 'img'), exist_ok=True)
    for viejo in glob.glob(os.path.join(DOCS, 'img', '*.webp')):
        os.remove(viejo)
    lectores = lectores_a_mostrar(reg)
    comun, semillas = semilla_comun(reg)
    r0 = next(iter(reg.values()))

    pruebas, refs = [], {}
    for pdf in PDFS:
        ruta_pdf = os.path.join(PDFS_DIR, f'singularidad_{pdf}.pdf')
        peso = os.path.getsize(ruta_pdf) if os.path.exists(ruta_pdf) and semilla_de(pdf) == comun else None
        sesiones = []
        for p_, ses, pags in SESIONES:
            if p_ != pdf:
                continue
            n = pags[0]
            ref = os.path.join(IMAGENES, f'referencia_{pdf}_p{n}.ppm')
            refs[(pdf, ses)] = leer_ppm(ref).astype(np.int16) if os.path.exists(ref) else None
            titulo, texto = SESION_TEXTO[ses]
            sesiones.append({'id': ses, 'pagina': n, 'titulo': titulo, 'texto': texto,
                             'referencia': miniatura(ref, f'img/referencia_{pdf}_p{n}.webp', Image)
                             if os.path.exists(ref) else None})
        pruebas.append({'id': pdf, 'fichero': f'singularidad_{pdf}.pdf', 'peso': peso,
                        'descripcion': md_html(MONSTRUOS[pdf]), 'sesiones': sesiones})

    resultados = {}
    for l in lectores:
        for pdf, ses, pags in SESIONES:
            r = reg.get((l, pdf, ses))
            if r is None:
                continue
            n = pags[0]
            clase, s, motivo = valor_paso(r, veredictos, 'pagina', n)
            c_abrir, s_abrir, m_abrir = valor_paso(r, veredictos, 'abrir')
            img = os.path.join(IMAGENES, f'{l}_{pdf}_p{n}.ppm')
            dif = None
            if os.path.exists(img) and refs[(pdf, ses)] is not None:
                a, b = leer_ppm(img).astype(np.int16), refs[(pdf, ses)]
                if a.shape == b.shape:
                    dif = round(float(np.abs(a - b).mean()), 3)
            resultados[f'{l}:{pdf}:{ses}'] = {
                'clase': clase, 'pagina': s, 'motivo': motivo,
                'clase_abrir': c_abrir, 'abrir': s_abrir, 'motivo_abrir': m_abrir,
                'cpu': r['cpu'], 'rss_mb': r['rss_mb'], 'cortado': r['estado'] in ('limite', 'memoria'),
                'limite': r['limite'], 'fecha': r['fecha'][:10], 'dif': dif,
                'imagen': miniatura(img, f'img/{l}_{pdf}_p{n}.webp', Image) if os.path.exists(img) else None,
            }

    datos = {
        'repo': REPO, 'maquina': r0['maquina'], 'lado': r0['lado'], 'limite': r0['limite'],
        'memoria_gb': MEMORIA_GB, 'semilla': comun, 'actualizado': max(r['fecha'] for r in reg.values())[:10],
        'metodo': md_bloques(TEXTO_LECTORES.format(semilla=comun)),
        'lectores': [{'id': l, 'nombre': nombre_motor(reg, l), 'nota': LECTORES[l], 'autor': AUTORES.get(l),
                      'emoji': EMOJI.get(l), 'semilla': semillas.get(l)}
                     for l in lectores],
        'pruebas': pruebas, 'resultados': resultados,
    }
    with open(os.path.join(DOCS, 'datos.js'), 'w') as f:
        f.write('// Generado por medir/arena.py web: no editar a mano.\nwindow.ARENA = ')
        json.dump(datos, f, ensure_ascii=False, indent=1)
        f.write(';\n')
    imgs = glob.glob(os.path.join(DOCS, 'img', '*.webp'))
    print(f'docs/datos.js y {len(imgs)} imágenes ({sum(map(os.path.getsize, imgs)) / 2**20:.1f} MB)')


# --------------------------------------------------------------------------------------------- hoja

def hoja(_args):
    """Hoja de miniaturas (filas: lectores; columnas: pruebas) en medir/hoja.png, enlazada desde el README.

    Las celdas N/A llevan borde rojo; donde no hay imagen se escribe el motivo. Necesita Pillow.
    """
    try:
        from PIL import Image, ImageDraw, ImageFont
    except ImportError:
        raise SystemExit('la hoja necesita Pillow: pip install pillow')
    if not glob.glob(os.path.join(IMAGENES, 'referencia_*.ppm')):
        print('aviso: faltan las respuestas correctas (python3 medir/referencia.py)', file=sys.stderr)
    reg = ultimos()
    veredictos = cargar_veredictos()
    cols = [(pdf, ses, p) for pdf, ses, pags in SESIONES for p in pags]
    lectores = lectores_a_mostrar(reg)
    M, BORDE, IZQ, CAB, SEP = 180, 4, 150, 46, 10  # miniatura, borde rojo, nombres, cabecera, separación
    im = Image.new('RGB', (IZQ + len(cols) * (M + SEP), CAB + (len(lectores) + 1) * (M + SEP)), (40, 40, 44))
    d = ImageDraw.Draw(im)

    def fuente(tam):
        for f in ('/System/Library/Fonts/Helvetica.ttc', '/System/Library/Fonts/Supplemental/Arial.ttf',
                  '/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf'):
            if os.path.exists(f):
                return ImageFont.truetype(f, tam)
        return ImageFont.load_default()
    f_cab, f_txt = fuente(15), fuente(13)

    def emoji(texto, x, y):
        """El emoji del lector en el centro de la celda (fuente de color de Apple; si no, texto)."""
        ruta = '/System/Library/Fonts/Apple Color Emoji.ttc'
        try:
            dibujo = Image.new('RGBA', (200, 200), (0, 0, 0, 0))
            ImageDraw.Draw(dibujo).text((20, 20), texto, font=ImageFont.truetype(ruta, 160), embedded_color=True)
            dibujo = dibujo.crop(dibujo.getbbox())
            dibujo.thumbnail((M * 2 // 3, M * 2 // 3))
            im.paste(dibujo, (x + (M - dibujo.width) // 2, y + (M - dibujo.height) // 2), dibujo)
        except (OSError, ValueError, TypeError):
            d.text((x + 10, y + 10), texto, font=f_txt, fill=(200, 200, 200))

    def envolver(texto, x, y, ancho_max, color, fnt=f_txt):
        linea = ''
        for palabra in texto.split():
            prueba = f'{linea} {palabra}'.strip()
            if d.textlength(prueba, font=fnt) > ancho_max and linea:
                d.text((x, y), linea, font=fnt, fill=color)
                y += fnt.size + 4
                linea = palabra
            else:
                linea = prueba
        if linea:
            d.text((x, y), linea, font=fnt, fill=color)

    for j, (pdf, ses, p) in enumerate(cols):
        x = IZQ + j * (M + SEP)
        d.text((x, 6), pdf, font=f_cab, fill='white')
        d.text((x, 25), f'pág. {p:,}'.replace(',', '.'), font=f_txt, fill=(170, 170, 170))
    envolver('Respuesta correcta', 10, CAB + M // 2 - 18, IZQ - 20, (150, 220, 150), f_cab)
    for j, (pdf, ses, p) in enumerate(cols):
        ruta = os.path.join(IMAGENES, f'referencia_{pdf}_p{p}.ppm')
        if os.path.exists(ruta):
            mini = Image.fromarray(leer_ppm(ruta))
            mini.thumbnail((M - 2 * BORDE, M - 2 * BORDE))
            im.paste(mini, (IZQ + j * (M + SEP) + BORDE, CAB + BORDE))
        else:
            d.text((IZQ + j * (M + SEP) + 10, CAB + 10), 'no calculada', font=f_txt, fill=(120, 120, 126))
    for i, l in enumerate(lectores, 1):
        y = CAB + i * (M + SEP)
        envolver(nombre_motor(reg, l), 10, y + M // 2 - 18, IZQ - 20, 'white', f_cab)
        for j, (pdf, ses, p) in enumerate(cols):
            x = IZQ + j * (M + SEP)
            if l in EMOJI:
                d.rectangle([x, y, x + M - 1, y + M - 1], outline=(90, 90, 96), width=2)
                emoji(EMOJI[l], x, y)
                continue
            r = reg.get((l, pdf, ses))
            clase, s, motivo = valor_paso(r, veredictos, 'pagina', p)
            es_na = clase == 'na'
            if not es_na:
                motivo = '—' if r is None else fmt_lim(r) if clase == 'limite' else fmt_s(s)
            ruta = os.path.join(IMAGENES, f'{l}_{pdf}_p{p}.ppm')
            if os.path.exists(ruta):
                mini = Image.fromarray(leer_ppm(ruta))
                mini.thumbnail((M - 2 * BORDE, M - 2 * BORDE))
                if es_na:
                    d.rectangle([x, y, x + M - 1, y + M - 1], fill=(220, 40, 40))
                im.paste(mini, (x + (M - mini.width) // 2, y + (M - mini.height) // 2))
            else:
                d.rectangle([x, y, x + M - 1, y + M - 1], outline=(220, 40, 40) if es_na else (90, 90, 96), width=2)
                envolver(('N/A: ' + motivo) if es_na else motivo, x + 10, y + 10, M - 20,
                         (255, 150, 150) if es_na else (200, 200, 200))
    # PNG con paleta: la hoja va al repo y conviene que pese poco.
    im.quantize(colors=256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE).save(HOJA, optimize=True)
    print(f'{HOJA}: {os.path.getsize(HOJA) / 1024:.0f} KB')


def ronda(args):
    """Una ronda completa y a ciegas: PDFs con semilla nueva, todos los lectores, respuestas correctas, web y README."""
    subprocess.run([sys.executable, os.path.join(RAIZ, 'generar.py'), 'todos'], check=True)
    medir(argparse.Namespace(lectores=[l for l in LECTORES if l not in SIN_MEDIR], pdfs=PDFS, sesiones=None, limite=args.limite))
    subprocess.run([sys.executable, os.path.join(MEDIR, 'referencia.py')], check=True)
    hoja(args)
    web(args)
    tabla_cmd(args)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='orden', required=True)
    sub.add_parser('compilar').set_defaults(f=compilar)
    m = sub.add_parser('medir')
    m.add_argument('--lectores', nargs='+', default=[l for l in LECTORES if l not in SIN_MEDIR],
                   choices=list(LECTORES))
    m.add_argument('--pdfs', nargs='+', default=PDFS, choices=PDFS)
    m.add_argument('--sesiones', nargs='+', choices=['portada', 'aleatoria', 'honda', 'zoom'])
    m.add_argument('--limite', type=float, default=300, help='segundos por prueba (300)')
    m.set_defaults(f=medir)
    o = sub.add_parser('ronda')
    o.add_argument('--limite', type=float, default=300, help='segundos por prueba (300)')
    o.set_defaults(f=ronda)
    sub.add_parser('tabla').set_defaults(f=tabla_cmd)
    sub.add_parser('web').set_defaults(f=web)
    sub.add_parser('hoja').set_defaults(f=hoja)
    args = ap.parse_args()
    args.f(args)


if __name__ == '__main__':
    main()
