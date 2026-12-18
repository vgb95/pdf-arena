#!/usr/bin/env python3
"""Compara dos PPM P6 y resume sus diferencias para la CI de Anacleto.

    python3 comparar_ppm.py REFERENCIA.ppm COMPARADO.ppm
    python3 comparar_ppm.py REFERENCIA.ppm COMPARADO.ppm --umbral 16
    python3 comparar_ppm.py REFERENCIA.ppm COMPARADO.ppm --tolerancia-media 5
    python3 comparar_ppm.py REFERENCIA.ppm COMPARADO.ppm --mapa diferencias.pgm

La REFERENCIA suele ser el dibujo de MuPDF y el COMPARADO el de Anacleto. Se imprime el
tamaño de cada uno, la diferencia media por canal (global y de cada canal de color), la
máxima, el porcentaje de píxeles con algún canal por encima del umbral y el bbox de esos
píxeles (coordenadas inclusivas, con el origen arriba a la izquierda).

Opciones:
  --umbral N              diferencia por canal que cuenta como píxel distinto (0-255; por
                          defecto 32). Con 0 cuenta cualquier píxel que no sea idéntico.
  --tolerancia-media X    si la diferencia media global supera X, sale con 1.
  --mapa SALIDA.pgm       escribe el mapa de diferencias en gris (PGM binario P5): cada
                          píxel vale la mayor diferencia de sus tres canales.

Códigos de salida: 0 bien (o media dentro de la tolerancia), 1 la media supera la
tolerancia, 2 error (fichero ilegible, formato no admitido, truncado o tamaños distintos).

Solo se admiten P6 de 8 bits (valor máximo 255). La cabecera tolera comentarios y blancos
de más; un fichero truncado se informa con su nombre y cuántos bytes faltan. Solo
biblioteca estándar. También se puede importar: `leer_ppm(ruta)` y
`comparar(ancho, alto, a, b, umbral, con_mapa)`.
"""
import argparse
from pathlib import Path
import sys

BLANCOS = b' \t\n\r\v\f'


class ErrorPPM(Exception):
    """PPM ilegible o no admitido; main lo convierte en un error con código 2."""


def leer_ppm(ruta):
    """Lee un PPM binario P6 de 8 bits. Devuelve (ancho, alto, píxeles RGB como bytes)."""
    try:
        datos = Path(ruta).read_bytes()
    except OSError as e:
        raise ErrorPPM(f'no se puede leer {ruta}: {e.strerror or e}') from e

    campos = []
    pos = 0
    while len(campos) < 4:
        # Blancos y comentarios entre los campos de la cabecera.
        while pos < len(datos):
            if datos[pos] in BLANCOS:
                pos += 1
            elif datos[pos] == ord('#'):
                while pos < len(datos) and datos[pos] != ord('\n'):
                    pos += 1
            else:
                break
        inicio = pos
        while pos < len(datos) and datos[pos] not in BLANCOS:
            pos += 1
        if inicio == pos:
            raise ErrorPPM(f'{ruta}: cabecera PPM incompleta')
        campos.append(datos[inicio:pos])

    if campos[0] != b'P6':
        raise ErrorPPM(f'{ruta}: no es un PPM binario (P6): empieza por {campos[0]!r}')
    try:
        ancho, alto, maximo = int(campos[1]), int(campos[2]), int(campos[3])
    except ValueError as e:
        raise ErrorPPM(f'{ruta}: cabecera PPM con números no válidos') from e
    if ancho <= 0 or alto <= 0:
        raise ErrorPPM(f'{ruta}: dimensiones no válidas ({ancho}x{alto})')
    if maximo != 255:
        raise ErrorPPM(f'{ruta}: solo se admiten 8 bits por muestra (máximo 255), no {maximo}')

    # Tras el valor máximo va un solo blanco (un CRLF cuenta como uno).
    if pos >= len(datos) or datos[pos] not in BLANCOS:
        raise ErrorPPM(f'{ruta}: falta el blanco tras el valor máximo de la cabecera')
    if datos[pos] == ord('\r') and datos[pos + 1:pos + 2] == b'\n':
        pos += 1
    pos += 1

    esperados = ancho * alto * 3
    disponibles = len(datos) - pos
    if disponibles < esperados:
        raise ErrorPPM(
            f'{ruta}: está truncado: {disponibles} bytes de píxeles y se esperaban {esperados}')
    return ancho, alto, datos[pos:pos + esperados]


def comparar(ancho, alto, a, b, umbral=32, con_mapa=False):
    """Compara dos búferes RGB del mismo tamaño.

    Devuelve un diccionario con la media global y por canal, el máximo, los píxeles con
    algún canal por encima del umbral (recuento, total y fracción), su bbox (x0, y0, x1, y1,
    inclusivo; None si no hay) y, con con_mapa, el mapa de máximas diferencias.
    """
    n = ancho * alto
    if len(a) != 3 * n or len(b) != 3 * n:
        raise ValueError('los búferes no miden ancho * alto * 3')
    suma = [0, 0, 0]
    maximo = 0
    distintos = 0
    caja = None
    mapa = bytearray(n) if con_mapa else None

    if a != b:
        for i in range(n):
            p = 3 * i
            dr = abs(a[p] - b[p])
            dg = abs(a[p + 1] - b[p + 1])
            db = abs(a[p + 2] - b[p + 2])
            suma[0] += dr
            suma[1] += dg
            suma[2] += db
            d = dr if dr > dg else dg
            if db > d:
                d = db
            if d > maximo:
                maximo = d
            if d > umbral:
                distintos += 1
                x, y = i % ancho, i // ancho
                if caja is None:
                    caja = [x, y, x, y]
                else:
                    if x < caja[0]:
                        caja[0] = x
                    if y < caja[1]:
                        caja[1] = y
                    if x > caja[2]:
                        caja[2] = x
                    if y > caja[3]:
                        caja[3] = y
            if mapa is not None:
                mapa[i] = d

    return {
        'media': sum(suma) / (3 * n),
        'medias': tuple(s / n for s in suma),
        'maximo': maximo,
        'distintos': distintos,
        'total': n,
        'fraccion': distintos / n,
        'caja': tuple(caja) if caja is not None else None,
        'mapa': mapa,
    }


def escribir_mapa(ruta, ancho, alto, mapa):
    """Escribe el mapa de diferencias como PGM binario (P5) de 8 bits."""
    Path(ruta).write_bytes(f'P5\n{ancho} {alto}\n255\n'.encode('ascii') + bytes(mapa))


def main(argv=None):
    ap = argparse.ArgumentParser(
        description='Compara dos PPM P6 y resume sus diferencias (para la CI de Anacleto).')
    ap.add_argument('referencia', help='PPM de referencia (por ejemplo, el dibujo de MuPDF)')
    ap.add_argument('comparado', help='PPM que se compara (por ejemplo, el de Anacleto)')
    ap.add_argument('--umbral', type=int, default=32, metavar='N',
                    help='diferencia por canal que cuenta como píxel distinto '
                         '(0-255; por defecto 32)')
    ap.add_argument('--tolerancia-media', type=float, default=None, metavar='X',
                    help='sale con 1 si la diferencia media global supera X')
    ap.add_argument('--mapa', metavar='SALIDA.pgm',
                    help='escribe el mapa de diferencias en gris (P5)')
    args = ap.parse_args(argv)

    if not 0 <= args.umbral <= 255:
        ap.error(f'--umbral debe estar entre 0 y 255, no {args.umbral}')
    if args.tolerancia_media is not None and args.tolerancia_media < 0:
        ap.error(f'--tolerancia-media no puede ser negativa: {args.tolerancia_media}')

    try:
        ancho_a, alto_a, a = leer_ppm(args.referencia)
        ancho_b, alto_b, b = leer_ppm(args.comparado)
    except ErrorPPM as e:
        print(f'comparar_ppm: error: {e}', file=sys.stderr)
        return 2

    print(f'referencia: {args.referencia} {ancho_a}x{alto_a} '
          f'({ancho_a * alto_a * 3} bytes de píxeles)')
    print(f'comparado:  {args.comparado} {ancho_b}x{alto_b} '
          f'({ancho_b * alto_b * 3} bytes de píxeles)')
    if (ancho_a, alto_a) != (ancho_b, alto_b):
        print(f'comparar_ppm: error: tamaños distintos: {ancho_a}x{alto_a} y {ancho_b}x{alto_b}',
              file=sys.stderr)
        return 2

    r = comparar(ancho_a, alto_a, a, b, args.umbral, con_mapa=args.mapa is not None)
    print(f'diferencia media: {r["media"]:.3f} '
          f'(canales {r["medias"][0]:.3f}/{r["medias"][1]:.3f}/{r["medias"][2]:.3f})')
    print(f'diferencia máxima: {r["maximo"]}')
    print(f'píxeles con algún canal > {args.umbral}: {r["distintos"]} de {r["total"]} '
          f'({100 * r["fraccion"]:.3f} %)')
    if r['caja'] is None:
        print(f'bbox > {args.umbral}: ninguna diferencia')
    else:
        x0, y0, x1, y1 = r['caja']
        print(f'bbox > {args.umbral}: x {x0}..{x1}, y {y0}..{y1}')

    if args.mapa is not None:
        try:
            escribir_mapa(args.mapa, ancho_a, alto_a, r['mapa'])
        except OSError as e:
            print(f'comparar_ppm: error: no se puede escribir {args.mapa}: {e.strerror or e}',
                  file=sys.stderr)
            return 2
        print(f'mapa de diferencias: {args.mapa}')

    if args.tolerancia_media is not None:
        if r['media'] > args.tolerancia_media:
            print(f'tolerancia media {args.tolerancia_media:g}: SUPERADA')
            return 1
        print(f'tolerancia media {args.tolerancia_media:g}: OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
