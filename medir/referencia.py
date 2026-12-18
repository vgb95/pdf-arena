#!/usr/bin/env python3
"""Respuestas correctas de babel, oraculo, firmamento, guiones y ovillo, calculadas con numpy sin ningún lector de PDF.

    python3 medir/referencia.py      # escribe out/medidas/referencia_*.ppm

Salen de las mismas constantes que usa generar.py con sus parámetros por defecto. `arena.py hoja` las pone
en la primera fila, para comparar a ojo lo que dibuja cada lector.
"""
import math
import os
import sys

import numpy as np

RAIZ = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, RAIZ)
import generar as g  # noqa: E402

N = 1000  # lado en píxeles, como en arena.py
PISOS, ITERACIONES, LINEAS, AGUJAS = 42, 10_000, 1000, 333_334


def rgb(texto):
    return np.array([float(v) for v in texto.split()])


def centros(lado, dx=0.5, dy=0.5):
    """Coordenadas de los centros de los píxeles, con el origen en el centro de la página."""
    return np.meshgrid((np.arange(N) + dx) * lado / N - lado / 2, lado / 2 - (np.arange(N) + dy) * lado / N)


# ---------------------------------------------------------------- babel

def babel_torre(k):
    return np.array([rgb(g.tono(g.babel_tono(k, v))) for v in (0, 1)])


def babel_marco(k):
    return np.array([rgb(g.tono(g.babel_tono(k, v) + 0.5, 0.35)) for v in (0, 1)])


def babel_medias():
    """Color medio de una celda de cada nivel y variante, de dentro hacia fuera."""
    torre = sum(w * h for _, _, w, h in g.BABEL_TORRE) / 1e4
    marco = 1 - 0.94 ** 2
    med = [None] * PISOS + [np.ones((2, 3))]
    for k in range(PISOS - 1, -1, -1):
        fondo = med[k + 1].mean(0)
        med[k] = np.clip((1 - marco - torre) * fondo + torre * babel_torre(k) + marco * babel_marco(k), 0, 1)
    return med


def babel(x, y, pixel, nivel, medias):
    """Color en (x, y), en unidades de la celda de `nivel`. Al bajar del píxel se usa el color medio."""
    giros = np.radians(g.BABEL_GIROS)
    ox, oy = g.BABEL_ORIGEN
    res = np.zeros(x.shape + (3,))
    pend = np.ones(x.shape, bool)
    var = np.zeros(x.shape, int)
    while pixel <= 60 and nivel < PISOS:
        u, v = np.mod(x + ox, 100), np.mod(y + oy, 100)
        marco = (u < 3) | (u > 97) | (v < 3) | (v > 97)
        torre = np.zeros(x.shape, bool)
        for x0, y0, w, h in g.BABEL_TORRE:
            torre |= (u >= x0) & (u < x0 + w) & (v >= y0) & (v < y0 + h)
        m, t = pend & marco, pend & torre & ~marco
        res[m] = babel_marco(nivel)[var[m]]
        res[t] = babel_torre(nivel)[var[t]]
        pend &= ~(marco | torre)
        # Al nivel siguiente: inversa de su /Matrix, respecto al origen de esta celda.
        var = (u >= 50).astype(int)
        c, s = np.cos(giros[var]), np.sin(giros[var])
        u, v = u - ox, v - oy
        x, y = 10 * (c * u + s * v), 10 * (-s * u + c * v)
        pixel *= 10
        nivel += 1
    res[pend] = medias[nivel][var[pend]]
    return res


def ref_babel(zoom):
    medias = babel_medias()
    total = np.zeros((N, N, 3))
    S = 4  # muestras por lado de cada píxel
    for i in range(S):
        for j in range(S):
            x, y = centros(600, (i + 0.5) / S, (j + 0.5) / S)
            if zoom:
                # Ampliada, la página entera cae en el cielo de una única celda del nivel ZOOM-2 (60 pt por
                # unidad), a la que se llega siempre por la primera variante: se puede empezar ahí.
                k = g.BABEL_ZOOM - 2
                a = math.radians(g.BABEL_GIROS[0]) * k
                x, y = x / 60, y / 60
                x, y = math.cos(a) * x + math.sin(a) * y, -math.sin(a) * x + math.cos(a) * y
                total += babel(x, y, 0.01, k, medias)
            else:
                total += babel(x / 0.6, y / 0.6, 1.0, 0, medias)
    return total / S ** 2


# ---------------------------------------------------------------- oraculo

def ref_oraculo(dominio=g.ORACULO_DOM, trampas=False):
    x0, x1, y0, y1 = dominio
    x, y = centros(x1 - x0)
    c = (x + (x0 + x1) / 2 + 1j * (y + (y0 + y1) / 2)).ravel()
    z, idx, n = np.zeros_like(c), np.arange(c.size), np.zeros(c.size)
    for i in range(ITERACIONES):
        vivos = z.real ** 2 + z.imag ** 2 < 4
        z, c, idx = z[vivos], c[vivos], idx[vivos]
        z = z * z + c
        n[idx] += 1
        if trampas and i >= g.FIRMAMENTO_DESDE:
            # La trampa del firmamento (senos en grados, como en PostScript): zx = 100 y deja de iterar.
            k = g.FIRMAMENTO_K
            t = np.sin(np.radians(k * z.real)) * np.sin(np.radians(k * z.imag)) > g.FIRMAMENTO_U
            z[t] = 100 + 1j * z.imag[t]
    q = np.sqrt(n) * 40
    im = np.stack([(np.sin(np.radians(q + d)) + 1) / 2 for d in (0, 50, 110)], 1)
    im[n >= ITERACIONES] = 0
    return im.reshape(N, N, 3)


def ref_firmamento():
    return ref_oraculo(g.FIRMAMENTO_DOM, trampas=True)


# ---------------------------------------------------------------- guiones

def ref_guiones():
    """Cada franja deja pasar el fondo en la proporción de sus huecos."""
    x, y = centros(g.W_ABISMO)
    largo, n = g.W_ABISMO * 1.5, LINEAS // len(g.GUIONES_FAMILIAS)
    tinta = np.array([[g.guiones_tinta(i, n, f) for i in range(n)] for f in range(len(g.GUIONES_FAMILIAS))])
    im = np.ones((N, N, 3))
    for f, (ang, color) in enumerate(g.GUIONES_FAMILIAS):
        a = math.radians(ang)
        w = -math.sin(a) * x + math.cos(a) * y
        i = np.clip((w + largo / 2) * n / largo, 0, n - 1).astype(int)
        d = tinta[f][i][..., None]
        im = im * (1 - d) + d * rgb(color)
    return im


# ---------------------------------------------------------------- ovillo

def ref_ovillo():
    """Cobertura esperada de cada píxel, 1 - exp(-área de agujas / área): las agujas se solapan al azar."""
    v = g.ovillo_agujas(AGUJAS)
    a, b = (v[:, 0] + v[:, 2]) / 2, v[:, 1]
    largo = np.hypot(*(b - a).T)
    K = 2500  # muestras a lo largo de cada aguja
    area = np.zeros(N * N)
    for s in (np.arange(K) + 0.5) / K:
        p = a + (b - a) * s
        i = (p[:, 0] * N / g.W_ABISMO).astype(int)
        j = N - 1 - (p[:, 1] * N / g.W_ABISMO).astype(int)
        area += np.bincount(j * N + i, largo / K * g.OVILLO_ANCHO * (1 - s), N * N)
    cob = 1 - np.exp(-area / (g.W_ABISMO / N) ** 2)
    return (1 + cob[:, None] * (rgb("0.1 0.1 0.35") - 1)).reshape(N, N, 3)


def main():
    out = os.path.join(RAIZ, 'out', 'medidas')
    os.makedirs(out, exist_ok=True)
    for nombre, f in [('babel_p1', lambda: ref_babel(False)), ('babel_p2', lambda: ref_babel(True)),
                      ('oraculo_p1', ref_oraculo), ('firmamento_p1', ref_firmamento),
                      ('guiones_p1', ref_guiones), ('ovillo_p1', ref_ovillo)]:
        im = (np.clip(f(), 0, 1) * 255 + 0.5).astype(np.uint8)
        with open(os.path.join(out, f'referencia_{nombre}.ppm'), 'wb') as fich:
            fich.write(b'P6\n%d %d\n255\n' % (N, N) + im.tobytes())
        print(nombre, flush=True)


if __name__ == '__main__':
    main()
