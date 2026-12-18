"""Arnés de dibujo de Anacleto: compara sus páginas con una referencia.

    python3 medir/test_anacleto.py                          # usa las variantes que ya haya en out/
    python3 medir/test_anacleto.py --generar                 # las genera antes con generar.py (en CI)
    python3 medir/test_anacleto.py --pdfs fractal,babel --lado 600
    python3 medir/test_anacleto.py --referencia calculada   # solo las respuestas de referencia.py

Cada monstruo se genera en pequeño con --sufijo .peq y Anacleto dibuja sus páginas. Cada
página se compara con una referencia, elegida con --referencia:

- auto (por defecto): la respuesta calculada por medir/referencia.py
  (out/medidas/referencia_<monstruo>_p<N>.ppm) si existe y se puede comparar (mismo tamaño
  que el dibujo), y si no el PPM del lector de referencia (el primero de --lectores).
- lector: siempre el lector de referencia.
- calculada: siempre la calculada; las páginas sin ella se saltan.

referencia.py calcula con los parámetros por defecto de los monstruos y a 1000 px, así que
con las variantes pequeñas del arnés la calculada no suele encajar: auto solo la usa si el
PPM calculado mide lo mismo que el dibujo (si no, sigue con el lector). Cuando se usa la
calculada, el lector de referencia no se dibuja.

Las páginas se comparan con comparar_ppm.py, el mismo comparador de las pruebas de CI (se
carga por ruta porque no es un paquete): diferencia media por canal, tolerancia propia de
cada prueba (--tolerancia) y detección de páginas en blanco.

Sin --generar no se crea ningún PDF: las variantes que falten se saltan con aviso. Con
--generar se generan en out/ (en CI se pasa porque out/ no existe). Si faltan binarios,
también se salta con aviso.

Si la referencia no dibuja una página (error del adaptador, salida anormal o PPM
ausente), la comparación sale como SKIP con el motivo y no cuenta como fallo: solo falla
si la referencia dibuja y Anacleto no, o si difieren más de la tolerancia.

Con el lector de referencia, si el monstruo tiene 'referencia_fiable': False en CASOS
(guiones, fractal y abismo; ver el comentario de CASOS) y no se usa la referencia
calculada, la diferencia se imprime como INFO y se cuenta aparte en el resumen, sin
contar como OK ni como FALLO. Se mantienen SKIP si la referencia no dibuja y FALLO si
Anacleto no dibuja.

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
LOGS = OUT / 'logs'
MEDIDAS = OUT / 'medidas'
BIN = RAIZ / 'lectores' / 'bin'
GENERAR = RAIZ / 'generar.py'
COMPARADOR = RAIZ / 'medir' / 'adaptadores' / 'anacleto' / 'pruebas' / 'comparar_ppm.py'
SUFIJO = '.peq'

# Monstruo: argumentos reducidos de generar.py, páginas que se dibujan y tolerancia de la
# diferencia media por canal (0..255). La tolerancia se cambia con --tolerancia.
# referencia_fiable es False cuando el lector de referencia no sirve para juzgar:
# en guiones MuPDF pinta las líneas continuas en vez de los guiones (la arena oficial
# lo marca N/A) y en fractal y abismo su dibujo no es la verdad, hay que juzgarlo a
# ojo. En esos casos, sin referencia calculada, la diferencia sale como INFO y se
# cuenta aparte en el resumen. En el resto es True.
CASOS = {
    'fractal':   {'argumentos': ['--profundidad', '4'],                 'paginas': (1,),     'tolerancia': 12.0, 'referencia_fiable': False},
    'gigapixel': {'argumentos': ['--lado', '4200'],                     'paginas': (1,),     'tolerancia': 4.0,  'referencia_fiable': True},
    'abismo':    {'argumentos': ['--niveles', '6', '--profundo', '12'], 'paginas': (1,),     'tolerancia': 15.0, 'referencia_fiable': False},
    'malla':     {'argumentos': ['--rejilla', '300'],                   'paginas': (1,),     'tolerancia': 15.0, 'referencia_fiable': True},
    'babel':     {'argumentos': ['--pisos', '12'],                      'paginas': (1, 2),   'tolerancia': 12.0, 'referencia_fiable': True},
    'oraculo':   {'argumentos': ['--iteraciones', '500'],               'paginas': (1,),     'tolerancia': 12.0, 'referencia_fiable': True},
    'guiones':   {'argumentos': ['--lineas', '60'],                     'paginas': (1,),     'tolerancia': 15.0, 'referencia_fiable': False},
    'ovillo':    {'argumentos': ['--agujas', '5000'],                   'paginas': (1,),     'tolerancia': 25.0, 'referencia_fiable': True},
    'infinito':  {'argumentos': ['--paginas', '300'],                   'paginas': (1, 300), 'tolerancia': 12.0, 'referencia_fiable': True},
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


def ruta_log(lector, monstruo, n):
    """Log de una página: out/logs/<lector>_<monstruo>_p<N>.log."""
    return LOGS / f'{lector}_{monstruo}_p{n}.log'


def texto_ruta(ruta):
    """Ruta para el resumen: relativa a la raíz del repositorio cuando se puede."""
    try:
        return str(ruta.relative_to(RAIZ))
    except ValueError:
        return str(ruta)


def ruta_calculada(nombre, n):
    """PPM de la respuesta correcta de medir/referencia.py para esa página, si está."""
    return MEDIDAS / f'referencia_{nombre}_p{n}.ppm'


def tamano_ppm(ruta):
    """(ancho, alto) de un PPM legible, o None si no se puede leer."""
    try:
        ancho, alto, _ = comparar_ppm.leer_ppm(ruta)
    except comparar_ppm.ErrorPPM:
        return None
    return ancho, alto


def comparable(ruta_ref, dibujo):
    """Cierto si la referencia calculada se puede comparar con el dibujo de Anacleto.

    referencia.py calcula con los parámetros por defecto de cada monstruo y a 1000 px;
    el arnés dibuja variantes pequeñas con --lado. Si los tamaños no coinciden,
    comparar_ppm los rechaza, así que en auto se prefiere el lector de referencia.
    Sin dibujo (o ilegible) no hay tamaño que exigir: vale la calculada.
    """
    tam_ref = tamano_ppm(ruta_ref)
    if tam_ref is None:
        return False
    tam_mio = tamano_ppm(dibujo)
    return tam_mio is None or tam_ref == tam_mio


def escribir_log(ruta, codigo, stdout, stderr):
    """Vuelca la salida completa de una invocación; la primera línea es el código de salida."""
    ruta.parent.mkdir(parents=True, exist_ok=True)
    with open(ruta, 'w', encoding='utf-8', errors='replace') as f:
        f.write(f'código de salida: {codigo}\n')
        for titulo, texto in (('stdout', stdout), ('stderr', stderr)):
            if isinstance(texto, bytes):
                texto = texto.decode('utf-8', 'replace')
            texto = texto or ''
            f.write(f'== {titulo} ==\n')
            f.write(texto)
            if texto and not texto.endswith('\n'):
                f.write('\n')


def dibujar(binario, pdf, lado, prefijo, paginas, limite, lector, monstruo):
    """Dibuja `paginas` con un adaptador. Devuelve {número: ruta del PPM o texto del error}.

    La salida completa (stdout y stderr) de la invocación queda en
    out/logs/<lector>_<monstruo>_p<N>.log, con el código de salida en la primera línea:
    así no se pierde el informe de ASan/UBSan. Si la invocación dibuja varias páginas,
    la misma salida queda en el log de cada una.

    Un PPM ya escrito se conserva aunque el proceso muera después (por ejemplo, en otra
    página): esa página llegó a dibujarse y se puede comparar.
    """
    for n in paginas:
        Path(f'{prefijo}_p{n}.ppm').unlink(missing_ok=True)
        ruta_log(lector, monstruo, n).unlink(missing_ok=True)
    orden = [str(binario), str(pdf), str(lado), str(prefijo), *map(str, paginas)]
    try:
        r = subprocess.run(orden, capture_output=True, text=True, timeout=limite)
    except subprocess.TimeoutExpired as e:
        salida = {}
        for n in paginas:
            log = ruta_log(lector, monstruo, n)
            escribir_log(log, f'desconocido (no terminó en {limite:g} s)',
                         e.stdout, e.stderr)
            salida[n] = f'no terminó en {limite:g} s (log: {texto_ruta(log)})'
        return salida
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
        log = ruta_log(lector, monstruo, n)
        escribir_log(log, r.returncode, r.stdout, r.stderr)
        partes = []
        if 'error' in evento:
            partes.append(f"error del adaptador: {evento['error']}")
        # Con salida anormal se añade el texto del proceso, haya o no error del adaptador.
        if r.returncode != 0 and (partes or not ruta.exists()):
            partes.append(texto_proceso(r))
        if partes:
            motivo = '; '.join(partes)
            salida[n] = f'{motivo} (log: {texto_ruta(log)})'
        elif ruta.exists():
            salida[n] = ruta
        else:
            salida[n] = f'no escribió el PPM (log: {texto_ruta(log)})'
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


OK, FALLO, SKIP, INFO = 'OK', 'FALLO', 'SKIP', 'INFO'


def comparar_pagina(ruta_ref, ruta_mia, tolerancia, nombre_ref, nombre_mia,
                    referencia_fiable=True):
    """Compara una página con comparar_ppm. Devuelve (estado, texto).

    El estado es OK, FALLO, SKIP o INFO. Si la referencia no dibujó la página (texto del error
    en vez de ruta o PPM ilegible), no se puede juzgar a Anacleto: SKIP con el motivo.
    Si la referencia de lector no es fiable (referencia_fiable=False), la diferencia se
    devuelve como INFO para tenerla sin contar como OK ni como FALLO; se mantienen
    SKIP si la referencia no dibujó y FALLO si Anacleto no dibujó.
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
    if not referencia_fiable:
        return INFO, resumir(resultado, tolerancia)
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
    ap.add_argument('--referencia', choices=('auto', 'lector', 'calculada'), default='auto',
                    help='referencia de cada página: auto (por defecto) usa la calculada por '
                         'medir/referencia.py si existe y se puede comparar, y si no el lector; '
                         'lector fuerza el lector; calculada fuerza out/medidas/referencia_*.ppm '
                         '(las páginas sin ella se saltan)')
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

    # En calculada nunca se dibuja el lector de referencia: solo hace falta Anacleto.
    necesarios = (nombre_mia,) if args.referencia == 'calculada' else (nombre_ref, nombre_mia)
    binarios = {nombre: BIN / nombre for nombre in necesarios}
    faltan = [str(ruta) for ruta in binarios.values() if not ruta.exists()]
    if faltan:
        print(f'Anacleto: faltan binarios ({", ".join(faltan)}); no hay nada que comparar.')
        print('  Compílalos con: python3 medir/arena.py compilar')
        return 0

    comparaciones_ok = saltadas = fallos = no_fiables = 0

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
            dibujo = dibujar(binarios[nombre_mia], pdf, args.lado,
                             tmp / nombre_mia, caso['paginas'], args.limite,
                             nombre_mia, nombre)
            # Referencia de cada página: la calculada si vale, o el lector. Al lector solo
            # se le piden las páginas que no tienen una calculada utilizable.
            calculadas = {}
            pendientes = []
            for n in caso['paginas']:
                ruta = ruta_calculada(nombre, n)
                if args.referencia == 'lector':
                    pendientes.append(n)
                elif not ruta.exists():
                    if args.referencia == 'calculada':
                        calculadas[n] = None
                    else:
                        pendientes.append(n)
                elif args.referencia == 'calculada' or comparable(ruta, dibujo[n]):
                    calculadas[n] = ruta
                else:
                    print(f'{nombre} p{n}: {texto_ruta(ruta)} no se puede comparar con el '
                          f'dibujo; se usa {nombre_ref}')
                    pendientes.append(n)
            referencia = dibujar(binarios[nombre_ref], pdf, args.lado,
                                 tmp / nombre_ref, pendientes, args.limite,
                                 nombre_ref, nombre) if pendientes else {}
            for n in caso['paginas']:
                if n in calculadas:
                    if calculadas[n] is None:
                        print(f'{nombre} p{n}: {SKIP:<5} no existe '
                              f'{texto_ruta(ruta_calculada(nombre, n))}')
                        saltadas += 1
                        continue
                    ruta_ref = calculadas[n]
                    etiqueta = 'referencia calculada'
                    marca = '[referencia calculada] '
                else:
                    ruta_ref = referencia[n]
                    etiqueta = nombre_ref
                    marca = ''
                estado, texto = comparar_pagina(ruta_ref, dibujo[n],
                                                tolerancias[nombre],
                                                etiqueta, nombre_mia,
                                                referencia_fiable=n in calculadas
                                                or caso['referencia_fiable'])
                print(f'{nombre} p{n}: {estado:<5} {marca}{texto}')
                if estado == OK:
                    comparaciones_ok += 1
                elif estado == FALLO:
                    fallos += 1
                elif estado == INFO:
                    no_fiables += 1
                else:
                    saltadas += 1

    print()
    print(f'resumen: {comparaciones_ok} comparación(es) OK, {fallos} FALLO, '
          f'{saltadas} SKIP, {no_fiables} no fiable(s) (INFO)')
    return 1 if fallos else 0


if __name__ == '__main__':
    sys.exit(main())
