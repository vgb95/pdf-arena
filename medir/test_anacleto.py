"""Arnés de dibujo de Anacleto: compara sus páginas con las de MuPDF.

    python3 medir/test_anacleto.py            # usa las variantes que ya haya en out/
    python3 medir/test_anacleto.py --generar  # las genera antes con generar.py (en CI)

Cada monstruo se genera en pequeño con --sufijo .peq y se dibuja con lectores/bin/anacleto
y con lectores/bin/mupdf. Se comparan los PPM: diferencia media por canal, tolerancia propia
de cada prueba (--tolerancia) y detección de páginas en blanco.

Las variantes que falten se generan en out/ si existe out/ o se pasa --generar (en CI se
pasa --generar porque out/ no existe). Si no, solo se usan las que ya estén.

Solo biblioteca estándar. Si faltan los binarios o las variantes, se salta con un aviso.
Sale con 0 si todo cuadra y con 1 si alguna comparación falla.
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

RAIZ = Path(__file__).resolve().parent.parent
OUT = RAIZ / 'out'
BIN = RAIZ / 'lectores' / 'bin'
GENERAR = RAIZ / 'generar.py'
SUFIJO = '.peq'

# Monstruo: argumentos reducidos de generar.py, páginas que se dibujan y tolerancia de la
# diferencia media por canal (0..255). La tolerancia se cambia con --tolerancia.
CASOS = {
    'fractal':   {'argumentos': ['--profundidad', '4'],                 'paginas': (1,),     'tolerancia': 12.0},
    'gigapixel': {'argumentos': ['--lado', '4200'],                     'paginas': (1,),     'tolerancia': 4.0},
    'abismo':    {'argumentos': ['--niveles', '6', '--profundo', '12'], 'paginas': (1,),     'tolerancia': 15.0},
    'malla':     {'argumentos': ['--rejilla', '300'],                   'paginas': (1,),     'tolerancia': 15.0},
    'babel':     {'argumentos': ['--pisos', '12'],                      'paginas': (1, 2),   'tolerancia': 12.0},
    'oraculo':   {'argumentos': ['--iteraciones', '500'],               'paginas': (1,),     'tolerancia': 12.0},
    'guiones':   {'argumentos': ['--lineas', '60'],                     'paginas': (1,),     'tolerancia': 15.0},
    'ovillo':    {'argumentos': ['--agujas', '5000'],                   'paginas': (1,),     'tolerancia': 25.0},
    'infinito':  {'argumentos': ['--paginas', '300'],                   'paginas': (1, 300), 'tolerancia': 12.0},
}


def leer_ppm(ruta):
    """Lee un PPM binario (P6). Devuelve (ancho, alto, píxeles RGB de 8 bits)."""
    datos = Path(ruta).read_bytes()
    campos, pos = [], 0
    while len(campos) < 4:
        # Salta blancos y comentarios de la cabecera.
        while pos < len(datos) and (datos[pos:pos + 1].isspace() or datos[pos:pos + 1] == b'#'):
            if datos[pos:pos + 1] == b'#':
                while pos < len(datos) and datos[pos:pos + 1] != b'\n':
                    pos += 1
            else:
                pos += 1
        inicio = pos
        while pos < len(datos) and not datos[pos:pos + 1].isspace():
            pos += 1
        if inicio == pos:
            raise ValueError(f'cabecera PPM incompleta en {ruta}')
        campos.append(datos[inicio:pos])
    if campos[0] != b'P6':
        raise ValueError(f'{ruta} no es un PPM binario (P6)')
    ancho, alto = int(campos[1]), int(campos[2])
    if int(campos[3]) != 255:
        raise ValueError(f'{ruta} no tiene 8 bits por muestra')
    pixeles = datos[pos + 1:pos + 1 + ancho * alto * 3]
    if len(pixeles) != ancho * alto * 3:
        raise ValueError(f'{ruta} está truncado')
    return ancho, alto, pixeles


def comparar(a, b, n):
    """Diferencia media por canal, por canal, y fracción de píxeles con algún canal muy distinto."""
    dif = [abs(x - y) for x, y in zip(a, b)]
    canales = [sum(dif[c::3]) / n for c in range(3)]
    distintos = sum(1 for i in range(n) if max(dif[3 * i:3 * i + 3]) > 32) / n
    return sum(canales) / 3, canales, distintos


def blanca(pixeles):
    """Cierto si la imagen es blanca (o casi): así se detecta una página que no se dibujó."""
    return min(pixeles) >= 250


def generar(nombre, argumentos):
    """Genera la variante pequeña con generar.py. Devuelve True si sale bien."""
    orden = [sys.executable, str(GENERAR), nombre, '--sufijo', SUFIJO, *argumentos]
    print(f'generando {nombre} ...', flush=True)
    r = subprocess.run(orden, cwd=RAIZ, capture_output=True, text=True)
    if r.returncode != 0:
        detalle = (r.stderr.strip() or r.stdout.strip())[-800:]
        print(f'  FALLO generando {nombre} (código {r.returncode}):')
        print('  ' + detalle.replace('\n', '\n  '))
        return False
    return True


def dibujar(binario, pdf, lado, prefijo, paginas, limite):
    """Dibuja `paginas` con un adaptador. Devuelve {número: ruta del PPM o texto del error}."""
    for n in paginas:
        Path(f'{prefijo}_p{n}.ppm').unlink(missing_ok=True)
    orden = [str(binario), str(pdf), str(lado), str(prefijo), *map(str, paginas)]
    try:
        r = subprocess.run(orden, capture_output=True, text=True, timeout=limite)
    except subprocess.TimeoutExpired:
        return {n: f'no terminó en {limite:g} s' for n in paginas}
    eventos = {}
    for linea in r.stdout.splitlines():
        try:
            evento = json.loads(linea)
        except json.JSONDecodeError:
            continue
        if evento.get('paso') == 'pagina':
            eventos[evento.get('n')] = evento
    salida = {}
    for n in paginas:
        evento = eventos.get(n, {})
        ruta = Path(f'{prefijo}_p{n}.ppm')
        if 'error' in evento:
            salida[n] = f"error del adaptador: {evento['error']}"
        elif r.returncode != 0:
            salida[n] = f'salió con {r.returncode}: {(r.stderr.strip() or r.stdout.strip())[-300:]}'
        elif not ruta.exists():
            salida[n] = 'no escribió el PPM'
        else:
            salida[n] = ruta
    return salida


def comparar_pagina(ruta_ref, ruta_mia, tolerancia):
    """Compara una página. Devuelve (correcto, texto para el resumen)."""
    if isinstance(ruta_ref, str):
        return False, f'la referencia no dibujó: {ruta_ref}'
    if isinstance(ruta_mia, str):
        return False, f'Anacleto no dibujó: {ruta_mia}'
    try:
        ancho_ref, alto_ref, ref = leer_ppm(ruta_ref)
        ancho, alto, mio = leer_ppm(ruta_mia)
    except ValueError as e:
        return False, str(e)
    if (ancho_ref, alto_ref) != (ancho, alto):
        return False, f'tamaños distintos: referencia {ancho_ref}x{alto_ref}, Anacleto {ancho}x{alto}'
    if blanca(mio) and not blanca(ref):
        return False, 'Anacleto deja la página en blanco'
    if blanca(ref) and not blanca(mio):
        return False, 'la referencia sale en blanco (revisa la variante)'
    media, canales, distintos = comparar(ref, mio, ancho * alto)
    texto = (f'{media:.2f} de diferencia media (tolerancia {tolerancia:g}), '
             f'canales {canales[0]:.1f}/{canales[1]:.1f}/{canales[2]:.1f}, '
             f'{100 * distintos:.2f} % de píxeles distintos')
    return media <= tolerancia, texto


def main(argv=None):
    ap = argparse.ArgumentParser(
        description='Compara el dibujo de Anacleto con el de MuPDF en variantes pequeñas de los monstruos.')
    ap.add_argument('--generar', action='store_true',
                    help='genera las variantes con generar.py antes de dibujar (en CI se pasa)')
    ap.add_argument('--lado', type=int, default=300, help='lado mayor en píxeles (por defecto 300)')
    ap.add_argument('--limite', type=float, default=180.0, help='segundos por dibujo (por defecto 180)')
    ap.add_argument('--tolerancia', action='append', default=[], metavar='MONSTRUO=VALOR',
                    help='cambia la tolerancia de un monstruo (repetible; p. ej. ovillo=30)')
    args = ap.parse_args(argv)

    tolerancias = {nombre: caso['tolerancia'] for nombre, caso in CASOS.items()}
    for cambio in args.tolerancia:
        nombre, _, valor = cambio.partition('=')
        if nombre not in CASOS or not valor:
            ap.error(f'tolerancia mal formada: {cambio!r}; '
                     f'usa MONSTRUO=VALOR con MONSTRUO en {", ".join(CASOS)}')
        try:
            tolerancias[nombre] = float(valor)
        except ValueError:
            ap.error(f'tolerancia no numérica: {cambio!r}')

    anacleto, mupdf = BIN / 'anacleto', BIN / 'mupdf'
    faltan = [str(binario) for binario in (anacleto, mupdf) if not binario.exists()]
    if faltan:
        print(f'Anacleto: faltan binarios ({", ".join(faltan)}); no hay nada que comparar.')
        print('  Compílalos con: python3 medir/arena.py compilar')
        return 0

    puede_generar = args.generar or OUT.is_dir()
    comparaciones = saltadas = fallos = 0

    for nombre, caso in CASOS.items():
        pdf = OUT / f'singularidad_{nombre}{SUFIJO}.pdf'
        if not pdf.exists():
            if not puede_generar:
                print(f'{nombre}: saltado (falta {pdf.name}; usa --generar)')
                saltadas += 1
                continue
            if not generar(nombre, caso['argumentos']):
                fallos += 1
                continue
        with tempfile.TemporaryDirectory(prefix=f'anacleto_{nombre}_') as tmp:
            tmp = Path(tmp)
            referencia = dibujar(mupdf, pdf, args.lado, tmp / 'mupdf', caso['paginas'], args.limite)
            dibujo = dibujar(anacleto, pdf, args.lado, tmp / 'anacleto', caso['paginas'], args.limite)
            for n in caso['paginas']:
                comparaciones += 1
                correcto, texto = comparar_pagina(referencia[n], dibujo[n], tolerancias[nombre])
                print(f'{nombre} p{n}: {"OK   " if correcto else "FALLO"} {texto}')
                if not correcto:
                    fallos += 1

    print()
    print(f'resumen: {comparaciones} comparación(es), {fallos} fallo(s), '
          f'{saltadas} monstruo(s) saltado(s)')
    return 1 if fallos else 0


if __name__ == '__main__':
    sys.exit(main())
