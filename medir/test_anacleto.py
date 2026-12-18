"""Arnés de dibujo de Anacleto: compara sus páginas con las de un lector de referencia.

    python3 medir/test_anacleto.py                          # usa las variantes que ya haya en out/
    python3 medir/test_anacleto.py --generar                 # las genera antes con generar.py (en CI)
    python3 medir/test_anacleto.py --pdfs fractal,babel --lado 600

Cada monstruo se genera en pequeño con --sufijo .peq y se dibuja con los dos lectores de
--lectores: el primero es la referencia y el segundo el que se compara. Las páginas se
comparan con comparar_ppm.py, el mismo comparador de las pruebas de CI (se carga por ruta
porque no es un paquete): diferencia media por canal, tolerancia propia de cada prueba
(--tolerancia) y detección de páginas en blanco.

Sin --generar no se crea ningún PDF: las variantes que falten se saltan con aviso. Con
--generar se generan en out/ (en CI se pasa porque out/ no existe). Si faltan binarios,
también se salta con aviso.

Si la referencia no dibuja una página (error del adaptador, salida anormal o PPM
ausente), la comparación sale como SKIP con el motivo y no cuenta como fallo: solo falla
si la referencia dibuja y Anacleto no, o si difieren más de la tolerancia.

Solo biblioteca estándar. Sale con 0 si todo cuadra (o no hay nada que comparar), con 1 si
alguna comparación falla y con 2 si los argumentos no son válidos.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile

RAIZ = Path(__file__).resolve().parent.parent
OUT = RAIZ / 'out'
BIN = RAIZ / 'lectores' / 'bin'
GENERAR = RAIZ / 'generar.py'
COMPARADOR = RAIZ / 'medir' / 'adaptadores' / 'anacleto' / 'pruebas' / 'comparar_ppm.py'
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


def cargar_comparador(ruta=COMPARADOR):
    """Carga comparar_ppm.py por ruta: no es un paquete y no se duplica su código."""
    especificacion = importlib.util.spec_from_file_location('comparar_ppm', ruta)
    if especificacion is None or especificacion.loader is None:
        raise ImportError(f'no se puede cargar {ruta}')
    modulo = importlib.util.module_from_spec(especificacion)
    especificacion.loader.exec_module(modulo)
    return modulo


comparar_ppm = cargar_comparador()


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


def texto_proceso(r):
    """Motivo de una salida anormal: código y texto del proceso (stderr, o stdout si no hay)."""
    motivo = f'salió con {r.returncode}'
    texto = r.stderr.strip() or r.stdout.strip()
    if texto:
        motivo += f': {texto[-800:]}'
    return motivo


def dibujar(binario, pdf, lado, prefijo, paginas, limite):
    """Dibuja `paginas` con un adaptador. Devuelve {número: ruta del PPM o texto del error}.

    Un PPM ya escrito se conserva aunque el proceso muera después (por ejemplo, en otra
    página): esa página llegó a dibujarse y se puede comparar. El motivo de una salida
    anormal lleva el código y el texto del proceso.
    """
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
        partes = []
        if 'error' in evento:
            partes.append(f"error del adaptador: {evento['error']}")
        # Con salida anormal se añade el texto del proceso, haya o no error del adaptador.
        if r.returncode != 0 and (partes or not ruta.exists()):
            partes.append(texto_proceso(r))
        if partes:
            salida[n] = '; '.join(partes)
        elif ruta.exists():
            salida[n] = ruta
        else:
            salida[n] = 'no escribió el PPM'
    return salida


def resumir(resultado, tolerancia):
    """Texto del comparador: media, canales, máximo, píxeles distintos y bbox."""
    texto = (f'{resultado["media"]:.2f} de diferencia media (tolerancia {tolerancia:g}), '
             f'canales {resultado["medias"][0]:.1f}/{resultado["medias"][1]:.1f}/'
             f'{resultado["medias"][2]:.1f}, máximo {resultado["maximo"]}, '
             f'{100 * resultado["fraccion"]:.2f} % de píxeles distintos')
    if resultado['caja'] is not None:
        x0, y0, x1, y1 = resultado['caja']
        texto += f', bbox x {x0}..{x1}, y {y0}..{y1}'
    return texto


OK, FALLO, SKIP = 'OK', 'FALLO', 'SKIP'


def comparar_pagina(ruta_ref, ruta_mia, tolerancia, nombre_ref, nombre_mia):
    """Compara una página con comparar_ppm. Devuelve (estado, texto).

    El estado es OK, FALLO o SKIP. Si la referencia no dibujó la página (texto del error
    en vez de ruta o PPM ilegible), no se puede juzgar a Anacleto: SKIP con el motivo.
    """
    if isinstance(ruta_ref, str):
        return SKIP, f'{nombre_ref} no dibujó: {ruta_ref}'
    if isinstance(ruta_mia, str):
        return FALLO, f'{nombre_mia} no dibujó: {ruta_mia}'
    try:
        ancho_ref, alto_ref, ref = comparar_ppm.leer_ppm(ruta_ref)
    except comparar_ppm.ErrorPPM as e:
        return SKIP, f'{nombre_ref} no dibujó: {e}'
    try:
        ancho, alto, mia = comparar_ppm.leer_ppm(ruta_mia)
    except comparar_ppm.ErrorPPM as e:
        return FALLO, f'{nombre_mia} no dibujó: {e}'
    if (ancho_ref, alto_ref) != (ancho, alto):
        return FALLO, (f'tamaños distintos: {nombre_ref} {ancho_ref}x{alto_ref}, '
                       f'{nombre_mia} {ancho}x{alto}')
    if blanca(mia) and not blanca(ref):
        return FALLO, f'{nombre_mia} deja la página en blanco'
    if blanca(ref) and not blanca(mia):
        return FALLO, f'{nombre_ref} sale en blanco (revisa la variante)'
    try:
        resultado = comparar_ppm.comparar(ancho_ref, alto_ref, ref, mia)
    except ValueError as e:
        return FALLO, str(e)
    return ((OK if resultado['media'] <= tolerancia else FALLO),
            resumir(resultado, tolerancia))


def lista(texto, permitidos, opcion, ap):
    """Parte 'a,b' y comprueba que todos los nombres están entre los permitidos."""
    nombres = [nombre.strip() for nombre in texto.split(',') if nombre.strip()]
    if not nombres:
        ap.error(f'--{opcion} no puede estar vacío')
    desconocidos = [nombre for nombre in nombres if nombre not in permitidos]
    if desconocidos:
        ap.error(f'--{opcion}: no conozco {", ".join(desconocidos)}; '
                 f'usa {", ".join(permitidos)}')
    return nombres


def lista_lectores(texto, ap):
    """Parte 'a,b': exactamente dos binarios distintos de lectores/bin."""
    nombres = [nombre.strip() for nombre in texto.split(',') if nombre.strip()]
    if len(nombres) != 2 or nombres[0] == nombres[1]:
        ap.error('--lectores necesita dos lectores distintos: a,b')
    for nombre in nombres:
        if nombre in ('.', '..') or nombre != Path(nombre).name:
            ap.error(f'--lectores: nombre de lector no válido: {nombre!r}')
    return nombres


def main(argv=None):
    ap = argparse.ArgumentParser(
        description='Compara el dibujo de Anacleto con el de un lector de referencia '
                    'en variantes pequeñas de los monstruos.')
    ap.add_argument('--generar', action='store_true',
                    help='genera las variantes con generar.py antes de dibujar (en CI se '
                         'pasa; sin esto no se crea ningún PDF)')
    ap.add_argument('--pdfs', default=','.join(CASOS), metavar='A,B',
                    help='monstruos que se prueban, separados por comas '
                         f'(por defecto todos: {",".join(CASOS)})')
    ap.add_argument('--lectores', default='mupdf,anacleto', metavar='A,B',
                    help='lectores separados por comas (nombres de lectores/bin): el primero '
                         'es la referencia y el segundo el que se compara '
                         '(por defecto mupdf,anacleto)')
    ap.add_argument('--lado', type=int, default=300, help='lado mayor en píxeles (por defecto 300)')
    ap.add_argument('--limite', type=float, default=180.0, help='segundos por dibujo (por defecto 180)')
    ap.add_argument('--tolerancia', action='append', default=[], metavar='MONSTRUO=VALOR',
                    help='cambia la tolerancia de un monstruo (repetible; p. ej. ovillo=30)')
    args = ap.parse_args(argv)

    if args.lado <= 0:
        ap.error(f'--lado debe ser positivo, no {args.lado}')
    if args.limite <= 0:
        ap.error(f'--limite debe ser positivo, no {args.limite:g}')

    pdfs = list(dict.fromkeys(lista(args.pdfs, CASOS, 'pdfs', ap)))
    nombre_ref, nombre_mia = lista_lectores(args.lectores, ap)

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

    binarios = {nombre: BIN / nombre for nombre in (nombre_ref, nombre_mia)}
    faltan = [str(ruta) for ruta in binarios.values() if not ruta.exists()]
    if faltan:
        print(f'Anacleto: faltan binarios ({", ".join(faltan)}); no hay nada que comparar.')
        print('  Compílalos con: python3 medir/arena.py compilar')
        return 0

    comparaciones_ok = saltadas = fallos = 0

    for nombre in pdfs:
        caso = CASOS[nombre]
        pdf = OUT / f'singularidad_{nombre}{SUFIJO}.pdf'
        if not pdf.exists():
            if not args.generar:
                print(f'{nombre}: saltado (falta {pdf.name}; usa --generar)')
                saltadas += 1
                continue
            if not generar(nombre, caso['argumentos']):
                fallos += 1
                continue
        with tempfile.TemporaryDirectory(prefix=f'anacleto_{nombre}_') as tmp:
            tmp = Path(tmp)
            referencia = dibujar(binarios[nombre_ref], pdf, args.lado,
                                 tmp / nombre_ref, caso['paginas'], args.limite)
            dibujo = dibujar(binarios[nombre_mia], pdf, args.lado,
                             tmp / nombre_mia, caso['paginas'], args.limite)
            for n in caso['paginas']:
                estado, texto = comparar_pagina(referencia[n], dibujo[n],
                                                tolerancias[nombre],
                                                nombre_ref, nombre_mia)
                print(f'{nombre} p{n}: {estado:<5} {texto}')
                if estado == OK:
                    comparaciones_ok += 1
                elif estado == FALLO:
                    fallos += 1
                else:
                    saltadas += 1

    print()
    print(f'resumen: {comparaciones_ok} comparación(es) OK, {fallos} FALLO, '
          f'{saltadas} SKIP')
    return 1 if fallos else 0


if __name__ == '__main__':
    sys.exit(main())
