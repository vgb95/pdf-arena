#!/usr/bin/env python3
"""
Generador de PDFs "singularidad": ficheros PDF válidos según la especificación
(ISO 32000) diseñados para llevar al límite a un visor de PDF.

Cada monstruo ataca un punto débil distinto:

  fractal    Pesa unos KB. XObjects anidados (DAG, sin recursión ilegal): cada
             nivel dibuja 5 veces el anterior dentro de grupos de transparencia
             aislados, con modos de fusión y máscaras suaves. Las hojas son
             rosetas de cientos de curvas Bézier rellenas con un sombreado
             definido por una función PostScript (tipo 4) que se evalúa por píxel.
             Coste = 5^profundidad.

  abismo     Una sola página de 14400 x 14400 unidades con /UserUnit 75000:
             ~381 km x 381 km (el máximo que permite la especificación).
             Un "plano urbano" en quadtree con detalle a todos los niveles de
             zoom: millones de rectángulos en un único path, un millón de
             edificios rellenos y más de un millón de rótulos. Además, una
             cadena de zoom que baja hasta celdas de ~0,1 mm (rompe la
             precisión de float32).

  gigapixel  Una única imagen de 46341 x 46341 px (> 2^31 píxeles, desborda
             contadores int32), RGB, ~6,4 GB sin comprimir.

  infinito   1.000.000 de páginas metidas en un laberinto:
             - árbol de páginas degenerado de 1.000.000 de niveles de profundidad
               (cada nodo contiene una página y el siguiente nodo);
             - todos los diccionarios comprimidos en object streams repartidos al
               azar, con un xref stream como índice;
             - /MediaBox, /Rotate y /Resources heredados de nodos que pueden estar
               miles de niveles más arriba (/Resources solo existe en la raíz);
             - cada página dibuja un fractal de 3.125 rosetas con transparencias,
               con una rotación y escala distintas;
             - tamaños desde 30x30 pt hasta 381 km, 1.000.000 de marcadores y
               /PageMode /UseOutlines para que se abra la barra lateral.

  malla      Dos sombreados de malla de Gouraud (tipo 5) de 3000x3000 vértices
             (36 millones de triángulos, plegados sobre sí mismos), uno de ellos
             usando al otro como máscara de luminancia con modo de fusión Hue.

  babel      Patrones de mosaico anidados 42 veces, cada uno con 10x10 celdas de
             los dos siguientes: 10^84 celdas, más que átomos el universo observable. Las
             últimas son menores que la longitud de Planck. La página 2 es la
             primera ampliada 10^20 veces.

  oraculo    Conjunto de Mandelbrot calculado por el propio PDF, con una función
             PostScript sin bucles que lleva 10.000 iteraciones desenrolladas y se
             evalúa en cada píxel.

  firmamento El oráculo encuadrado en el cardioide, con trampas diminutas que solo se
             activan pasadas 400 iteraciones: un cielo de estrellas dentro del negro,
             que pierde quien rellene un bloque porque todo su borde llega al tope.

  enigma     Cada píxel cifra sus coordenadas con 100.000 rondas de una red de Feistel, con
             enteros: sin ciclos, sin bloques repetidos y sin parecido entre vecinos. No hay
             atajo: hay que calcularlo todo.

  guiones    Mil líneas discontinuas con guiones de una millonésima de punto: unos
             10^13 guiones. Lo que hay que ver es el tono medio de cada línea.

  ovillo     Un único path relleno con un millón de aristas que cruzan la página de
             lado a lado y se cortan entre sí.

  cebolla    100.000 recortes circulares seguidos, sin q ni Q, cada uno con la página entera
             pintada debajo: el recorte es la intersección de todos los anteriores.

Cada vez que se ejecuta, los escribe de otra forma equivalente, según una semilla: otros nombres
de recursos, otro orden de claves, otros operadores, los mismos números escritos de otra manera,
contenidos partidos... El dibujo es siempre el mismo. Así un lector no puede hacerse el listo
reconociendo cómo está escrito el fichero. La semilla queda en un comentario al principio del PDF.

Uso:
  python3 generar.py todos
  python3 generar.py todos --semilla 123    # para repetir unos PDFs concretos
  python3 generar.py fractal --profundidad 11
  python3 generar.py abismo --niveles 10
  python3 generar.py gigapixel --lado 46341
  python3 generar.py infinito --paginas 1000000
  python3 generar.py malla --rejilla 3000
  python3 generar.py babel --pisos 42
  python3 generar.py oraculo --iteraciones 10000
  python3 generar.py firmamento --iteraciones 10000
  python3 generar.py guiones --lineas 1000 --periodo 2e-6
  python3 generar.py ovillo --agujas 333334
  python3 generar.py enigma --rondas 100000
  python3 generar.py cebolla --vueltas 50

Sin dependencias salvo numpy.
"""
import argparse
import itertools
import math
import os
import random
import re
import secrets
import sys
import time
import zlib
from decimal import Decimal

import numpy as np


# --------------------------------------------------------------------------
# Pluma: el mismo dibujo, escrito de otra forma
# --------------------------------------------------------------------------
RECURSOS = ("F", "Fr", "F1", "G0", "G1", "G2", "G3", "Sh", "Sh0", "M", "S1", "S2", "GA", "GB", "P", "A", "B", "Im")
GEOMETRIA = ("/MediaBox", "/BBox", "/Coords", "/Domain", "/Range", "/Matrix", "/Decode")


class Pluma:
    """
    Escribe contenidos, diccionarios y funciones PostScript de formas distintas pero equivalentes
    según la especificación, elegidas con una semilla. No toca la geometría, ni los colores, ni el
    orden de lo que se solapa: cambia cómo está escrito el PDF, nunca lo que hay que ver.

    En los textos puede haber huecos de str.format, como {0:.4f}: así se fabrican plantillas
    para los monstruos con millones de elementos.
    """
    TROZOS = re.compile(r"\((?:[^()\\]|\\.)*\)|<<|>>|<[0-9A-Fa-f\s]*>|[\[\]]|/[^\s\[\]<>()/]+|\{[^}]*\}|[^\s\[\]<>()/{]+")

    def __init__(self, semilla, monstruo):
        self.semilla = semilla
        self.r = random.Random(f"{semilla}:{monstruo}")
        letras = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
        usados = set(RECURSOS)
        self.alias = {}
        for n in RECURSOS:
            while True:
                a = self.r.choice(letras) + "".join(self.r.choices(letras + "0123456789", k=self.r.randint(1, 5)))
                if a not in usados:
                    break
            usados.add(a)
            self.alias["/" + n] = "/" + a

    def si(self, p=0.5):
        return self.r.random() < p

    # ---- piezas
    def numero(self, t, real=True):
        """Otra forma de escribir exactamente el mismo número."""
        if t[0] == "{":
            return t + "0" if t.endswith("f}") and self.si(0.3) else t
        signo, cifras = (t[0], t[1:]) if t[0] in "+-" else ("", t)
        if not re.fullmatch(r"\d+\.?\d*|\.\d+", cifras) or len(cifras) > 15:
            return t
        if "." not in cifras:
            if real and self.si(0.3):
                cifras += self.r.choice([".", ".0", ".00"])
        else:
            if self.si():
                cifras = cifras.rstrip("0")
            elif self.si():
                cifras += "0"
            if self.si() and cifras.startswith("0.") and len(cifras) > 2:
                cifras = cifras[1:]
        if not signo and self.si(0.1):
            signo = "+"
        return signo + cifras

    def unir(self, trozos, sobrio=False):
        """Une los trozos con los separadores que admite la sintaxis."""
        sal, previo = [], "["
        for t in trozos:
            if previo[-1] in "[]<>()" or t[0] in "[]<>()/":
                s = self.r.choice(("", " ")) if previo != "[" or sal else ""
            else:
                s = " "
            if s or t[0] == "/":
                x = self.r.random()
                if x < 0.12:
                    s = "\n"
                elif x < 0.2 and not sobrio:
                    s = self.r.choice(("  ", "\t", "\r\n", " \n  "))
                elif x < 0.21 and not sobrio:
                    s = f" %{self.r.randrange(10 ** 6)}\n"
            sal.append(s + t)
            previo = t
        return "".join(sal)

    # ---- diccionarios
    def dic(self, texto):
        """Un objeto PDF con las claves en otro orden y los recursos con otros nombres."""
        trozos = self.TROZOS.findall(texto)
        pos = 0

        def valor(clave):
            nonlocal pos
            t = trozos[pos]
            pos += 1
            if t == "<<":
                pares = []
                while trozos[pos] != ">>":
                    k = trozos[pos]
                    pos += 1
                    pares.append([self.alias.get(k, k)] + valor(k))
                pos += 1
                self.r.shuffle(pares)
                return ["<<"] + [x for par in pares for x in par] + [">>"]
            if t == "[":
                sal = [t]
                while trozos[pos] != "]":
                    sal += valor(clave)
                pos += 1
                return sal + ["]"]
            if pos + 1 < len(trozos) and trozos[pos + 1] == "R":
                pos += 2
                return [t, trozos[pos - 2], "R"]
            if clave in GEOMETRIA:
                return [self.numero(t)]
            return [t]
        return self.unir(valor(None))

    def dic_rapido(self, pares):
        """Como dic(), para millones de objetos sencillos: pares (clave, valor) ya escritos."""
        self.r.shuffle(pares)
        s = self.r.choice((" ", "\n", "", " "))
        return ("<<" + s + s.join([k + v if v[0] in "/[(<" and not s else k + " " + v for k, v in pares])
                + s + ">>").encode("latin-1")

    # ---- contenidos
    def rect(self, x, y, w, h, x2=None, y2=None):
        """Un rectángulo como `re` o con sus cuatro vértices, que según la especificación es lo mismo."""
        if x2 is None:
            x2, y2 = (format(Decimal(a) + Decimal(b), "f") for a, b in ((x, w), (y, h)))
        if self.si():
            return [([x, y, w, h], "re")]
        v = [(x, y), (x2, y), (x2, y2), (x, y2)]
        i = self.r.randrange(4)
        v = v[i:] + v[:i]
        if self.si():
            v.reverse()
        return [(list(v[0]), "m")] + [(list(p), "l") for p in v[1:]] + [([], "h")]

    def lado(self, x0, y0, x1, y1):
        """Un lado recto del punto actual (x0, y0) al (x1, y1): con `l`, o con `c`, `v` o `y` y los puntos
        de control en los extremos, que es el mismo segmento. Los argumentos ya vienen escritos."""
        x = self.r.random()
        if x < 0.7:
            return f"{x1} {y1} l"
        if x < 0.8:
            return f"{x0} {y0} {x1} {y1} {x1} {y1} c"
        if x < 0.9:
            return f"{x1} {y1} {x1} {y1} v"
        return f"{x0} {y0} {x1} {y1} y"

    def operaciones(self, texto):
        ops, args, nivel = [], [], 0
        for t in self.TROZOS.findall(texto):
            nivel += (t == "[") - (t == "]")
            if nivel or t[0] in "/(<[]{+-.0123456789":
                args.append(t)
            else:
                ops.append((args, t))
                args = []
        if args:
            raise ValueError(f"operandos sin operador: {args[:5]}")
        return ops

    def matriz(self, args):
        """Una `cm` como producto exacto de dos."""
        lineal, (tx, ty) = args[:4], args[4:]
        fijos = not any("{" in t for t in args)
        if lineal == ["1", "0", "0", "1"]:
            if fijos and self.si():
                a, b = self.r.randint(-99, 99), self.r.randint(-99, 99)
                return [(["1", "0", "0", "1", str(a), str(b)], "cm"),
                        (["1", "0", "0", "1", format(Decimal(tx) - a, "f"), format(Decimal(ty) - b, "f")], "cm")]
        elif (tx, ty) != ("0", "0") and self.si():
            return [(["1", "0", "0", "1", tx, ty], "cm"), (lineal + ["0", "0"], "cm")]
        elif fijos and self.si():
            return [(["2", "0", "0", "2", "0", "0"], "cm"),
                    ([format(Decimal(t) / 2, "f") for t in args], "cm")]
        return [(args, "cm")]

    def variar(self, ops):
        sal = []
        for args, op in ops:
            fijos = not any("{" in t for t in args)
            if op == "cm":
                sal += self.matriz(args)
            elif op == "re" and fijos:
                sal += self.rect(*args)
            elif op in ("rg", "RG") and self.si():
                may = op == "RG"
                sal += [(["/DeviceRGB"], "CS" if may else "cs"),
                        (args, self.r.choice(("SC", "SCN") if may else ("sc", "scn")))]
            elif op == "Td" and sal[-1][1] == "Tf" and self.si(0.3):
                fuente, cuerpo = sal.pop()[0]
                sal += [([fuente, "1"], "Tf"), ([cuerpo, "0", "0", cuerpo] + args, "Tm")]
            elif op == "Td" and sal[-1][1] in ("Tf", "BT") and self.si():
                sal.append((["1", "0", "0", "1"] + args, "Tm"))
            elif op == "Tj":
                t = args[0]
                if fijos and self.si(0.4):
                    t = "<" + t[1:-1].encode("latin-1").hex() + ">"
                sal.append((["[", t, "]"], "TJ") if self.si(0.4) else ([t], "Tj"))
            elif op == "d" and self.si():
                sal.append((["["] + 2 * args[1:args.index("]")] + args[args.index("]"):], "d"))
            elif op == "f" and sal and sal[-1][1] == "h" and self.si():
                sal[-1] = (args, "f")  # rellenar ya cierra el path
            elif op == "S" and sal and sal[-1][1] == "h" and self.si():
                sal[-1] = (args, "s")
            else:
                sal.append((args, op))
        return sal

    def escribir(self, ops, sobrio=False):
        trozos = []
        for args, op in ops:
            enteros = op in ("J", "j")
            trozos += [self.alias.get(t, t) if t[0] == "/" else t if enteros or t[0] in "[](<" else self.numero(t)
                       for t in args]
            trozos.append(op)
        return self.unir(trozos, sobrio)

    def contenido(self, texto, sobrio=False):
        """Un contenido completo, equilibrado en q/Q, escrito de otra forma."""
        ops = self.variar(self.operaciones(texto))
        if not sobrio and self.si():
            ops = [([], "q")] + ops + [([], "Q")]
        return self.escribir(ops, sobrio)

    def plantillas(self, n, f):
        """n formas distintas de una plantilla; f() devuelve cada vez una."""
        return [f() for _ in range(n)]

    def partir(self, texto, n):
        """Corta un contenido en n trozos, siempre entre elementos léxicos."""
        cortes = [m.start() for m in self.TROZOS.finditer(re.sub(r"%[^\n]*\n", lambda m: " " * len(m[0]), texto))][1:]
        cortes = sorted(self.r.sample(cortes, min(n - 1, len(cortes))))
        return [texto[a:b] for a, b in zip([0] + cortes, cortes + [len(texto)])]

    # ---- funciones PostScript de tipo 4
    def postscript(self, texto, p=0.35):
        """Cambia operadores por otros equivalentes. Nunca deja menos trabajo que el original."""
        t = re.findall(r"[{}]|[^\s{}]+", texto)
        num = re.compile(r"[-+]?\d*\.?\d+$")
        sal, i = [], 0
        while i < len(t):
            a, b, c = (t[i:i + 3] + ["", ""])[:3]
            if num.match(a) and num.match(b) and c == "roll":
                n, j = int(a), int(b)
                sal += [a, str(j - n if j > 0 else j + n) if self.si() else b, c]
                i += 3
            elif num.match(a) and b in ("add", "mul", "sub", "lt", "ge") and self.si(p):
                sal += {"add": [a, "exch", "add"], "mul": [a, "exch", "mul"], "sub": [a, "neg", "add"],
                        "lt": [a, "exch", "gt"], "ge": [a, "exch", "le"]}[b]
                i += 2
            elif a in ("add", "mul") and not num.match(t[i - 1]) and self.si(p / 2):
                sal += ["exch", a]
                i += 1
            elif a == "exch" and self.si(p / 2):
                sal += ["2", self.r.choice(("1", "-1")), "roll"]
                i += 1
            elif a == "dup" and self.si(p / 2):
                sal += self.r.choice((["0", "index"], ["1", "copy"]))
                i += 1
            else:
                # Los operandos de copy, index y roll tienen que seguir siendo enteros.
                sal.append(self.numero(a, False) if num.match(a) and "." in a else a)
                i += 1
        return " ".join(sal)


# --------------------------------------------------------------------------
# Escritor PDF mínimo, en streaming (no guarda nada grande en memoria)
# --------------------------------------------------------------------------
class PDF:
    """
    Por defecto usa una tabla xref clásica. Con objstm=K, los objetos escritos con
    obj_c() se empaquetan comprimidos en object streams de K objetos (PDF 1.5) y el
    índice final es un xref stream. Con nbuckets>1 cada objeto cae en un object
    stream elegido al azar, para destruir cualquier localidad.

    Con una Pluma, los diccionarios y contenidos salen escritos de otra forma y la semilla queda
    en un comentario al principio del fichero, donde la lee la arena.
    """

    def __init__(self, path, version="1.7", objstm=0, nbuckets=1, seed=0, pluma=None):
        self.path = path
        self.pluma = pluma
        self.f = open(path, "wb", buffering=16 * 1024 * 1024)
        self.off = []  # int = offset (tipo 1); (stm, idx) = dentro de object stream (tipo 2)
        self.objstm = objstm
        self.buckets = [[] for _ in range(max(1, nbuckets))]
        self.brng = np.random.default_rng(seed)
        self.bpick = iter(())
        self.f.write(b"%PDF-" + version.encode() + b"\n%\xe2\xe3\xcf\xd3\n")
        if pluma:
            self.f.write(b"%%semilla %d\n" % pluma.semilla)

    def obj_c(self, num, body):
        """Objeto no-stream que puede ir comprimido dentro de un object stream."""
        if not self.objstm:
            return self.obj(num, body)
        body = self.codificar(body)
        try:
            b = next(self.bpick)
        except StopIteration:
            self.bpick = iter(self.brng.integers(0, len(self.buckets), 1_000_000).tolist())
            b = next(self.bpick)
        bucket = self.buckets[b]
        bucket.append((num, body))
        self.off[num - 1] = -1  # pendiente
        if len(bucket) >= self.objstm:
            self._flush(bucket)
            bucket.clear()

    def _flush(self, items):
        if not items:
            return
        sn = self.alloc()
        header, pos = [], 0
        for idx, (num, body) in enumerate(items):
            header.append(b"%d %d" % (num, pos))
            pos += len(body) + 1
            self.off[num - 1] = (sn, idx)
        head = b" ".join(header) + b"\n"
        comp = zlib.compress(head + b"\n".join(b for _, b in items), 6)
        self.off[sn - 1] = self.f.tell()
        self.f.write(b"%d 0 obj\n<< /Type /ObjStm /N %d /First %d /Filter /FlateDecode /Length %d >>\nstream\n"
                     % (sn, len(items), len(head), len(comp)))
        self.f.write(comp)
        self.f.write(b"\nendstream\nendobj\n")

    def alloc(self, k=1):
        start = len(self.off) + 1
        self.off.extend([0] * k)
        return start

    def ids(self, k):
        start = self.alloc(k)
        return tuple(range(start, start + k))

    def codificar(self, body):
        """Los textos pasan por la pluma; los bytes ya vienen escritos."""
        if isinstance(body, bytes):
            return body
        return (self.pluma.dic(body) if self.pluma else body).encode("latin-1")

    def c(self, texto):
        """Un contenido, escrito por la pluma si la hay."""
        return self.pluma.contenido(texto) if self.pluma else texto

    def ps(self, texto, p=0.35):
        return self.pluma.postscript(texto, p) if self.pluma else texto

    def obj(self, num, body):
        body = self.codificar(body)
        self.off[num - 1] = self.f.tell()
        self.f.write(b"%d 0 obj\n" % num)
        self.f.write(body)
        self.f.write(b"\nendobj\n")

    def small_stream(self, num, dic, data):
        if isinstance(data, str):
            data = data.encode("latin-1")
        self.obj(num, b"<<" + dic.encode("latin-1") + b" /Length %d>>\nstream\n" % len(data)
                 + data + b"\nendstream")

    def contenidos(self, chunks, level=6):
        """Contenido de una página. Con pluma puede ir repartido en varios streams, que el lector
        tiene que unir. Devuelve el valor de /Contents y los bytes sin comprimir."""
        if not self.pluma:
            num = self.alloc()
            return f"{num} 0 R", self.stream(num, "", chunks, level=level)[0]
        n = self.pluma.r.choice((1, 2, 3, 4))
        if isinstance(chunks, list) and len(chunks) == 1:
            partes = [[t] for t in self.pluma.partir(chunks[0], n)]
        else:
            it = iter(chunks)
            partes = [itertools.islice(it, self.pluma.r.randint(1, 900)) for _ in range(n - 1)] + [it]
        refs, total = [], 0
        for parte in partes:
            refs.append(self.alloc())
            total += self.stream(refs[-1], "", parte, level=level)[0]
        if n == 1 and self.pluma.si():
            return f"{refs[0]} 0 R", total
        return "[" + " ".join(f"{k} 0 R" for k in refs) + "]", total

    def stream(self, num, dic, chunks, compress=True, level=6):
        """Escribe un stream a partir de un iterable de trozos, con /Length indirecto."""
        lref = self.alloc()
        self.off[num - 1] = self.f.tell()
        dic = f"<<{dic} /Length {lref} 0 R"
        if compress:
            dic += " /Filter [/FlateDecode]" if self.pluma and self.pluma.si() else " /Filter /FlateDecode"
        head = f"{num} 0 obj\n{self.pluma.dic(dic + '>>') if self.pluma else dic + '>>'}\nstream\n"
        self.f.write(head.encode("latin-1"))
        start = self.f.tell()
        raw = 0
        z = zlib.compressobj(level) if compress else None
        for c in chunks:
            if isinstance(c, str):
                c = c.encode("latin-1")
            raw += len(c)
            self.f.write(z.compress(c) if z else c)
        if z:
            self.f.write(z.flush())
        length = self.f.tell() - start
        self.f.write(b"\nendstream\nendobj\n")
        self.obj(lref, str(length))
        return raw, length

    def close(self, root, info_extra=""):
        info = self.alloc()
        self.obj(info, f"<< /Producer (generar.py - PDF singularidad) {info_extra}>>")
        if self.objstm:
            return self._close_xrefstream(root, info)
        missing = [i + 1 for i, o in enumerate(self.off) if o == 0]
        if missing:
            raise RuntimeError(f"objetos sin escribir: {missing[:10]}...")
        xref = self.f.tell()
        if xref > 9_999_999_999:
            raise RuntimeError("fichero > 10 GB: la tabla xref clásica no admite offsets tan grandes")
        n = len(self.off)
        self.f.write(f"xref\n0 {n + 1}\n0000000000 65535 f \n".encode())
        B = 200_000
        for i in range(0, n, B):
            self.f.write("".join("%010d 00000 n \n" % o for o in self.off[i:i + B]).encode())
        self.f.write(f"trailer\n<< /Size {n + 1} /Root {root} 0 R /Info {info} 0 R >>\n"
                     f"startxref\n{xref}\n%%EOF\n".encode())
        self.f.close()
        return os.path.getsize(self.path)

    def _close_xrefstream(self, root, info):
        for b in self.buckets:
            self._flush(b)
            b.clear()
        xs = self.alloc()
        self.off[xs - 1] = self.f.tell()
        bad = [i + 1 for i, o in enumerate(self.off) if o == 0 or o == -1]
        if bad:
            raise RuntimeError(f"objetos sin escribir: {bad[:10]}...")
        n = len(self.off)
        # W [1 6 2]: tipo, offset|nº object stream, generación|índice
        t, f1, f2 = [0], [0], [65535]
        for o in self.off:
            if type(o) is tuple:
                t.append(2); f1.append(o[0]); f2.append(o[1])
            else:
                t.append(1); f1.append(o); f2.append(0)
        f1 = np.array(f1, dtype=np.int64)
        f2 = np.array(f2, dtype=np.int64)
        ent = np.empty((n + 1, 9), dtype=np.uint8)
        ent[:, 0] = t
        for k in range(6):
            ent[:, 1 + k] = (f1 >> (8 * (5 - k))) & 0xFF
        ent[:, 7] = f2 >> 8
        ent[:, 8] = f2 & 0xFF
        comp = zlib.compress(ent.tobytes(), 6)
        self.f.write(f"{xs} 0 obj\n<< /Type /XRef /Size {n + 1} /W [1 6 2] /Root {root} 0 R "
                     f"/Info {info} 0 R /Filter /FlateDecode /Length {len(comp)} >>\nstream\n".encode())
        self.f.write(comp)
        self.f.write(f"\nendstream\nendobj\nstartxref\n{self.off[xs - 1]}\n%%EOF\n".encode())
        self.f.close()
        return os.path.getsize(self.path)


def human(nbytes):
    for u in ["B", "KB", "MB", "GB", "TB"]:
        if nbytes < 1024 or u == "TB":
            return f"{nbytes:.1f} {u}"
        nbytes /= 1024


def mat_valores(scale, deg, cx, cy, child_c=500.0):
    """Matriz que escala+rota un hijo de 1000x1000 y pone su centro en (cx, cy)."""
    a = math.radians(deg)
    c, s = math.cos(a) * scale, math.sin(a) * scale
    tx = cx - (c * child_c - s * child_c)
    ty = cy - (s * child_c + c * child_c)
    return c, s, tx, ty


def mat(*args):
    c, s, tx, ty = mat_valores(*args)
    return f"{c:.6f} {s:.6f} {-s:.6f} {c:.6f} {tx:.4f} {ty:.4f} cm"


def rosette(K, cx=500.0, cy=500.0, R=470.0, petals=7, wob=3, pluma=None):
    """Path cerrado con K curvas Bézier cúbicas. Con pluma empieza en otro punto o va en el otro sentido."""
    pts = []
    for i in range(K + 1):
        a = 2 * math.pi * i / K
        r = R * (0.55 + 0.45 * math.sin(petals * a) * math.cos(wob * a))
        pts.append((a, r))
    da = 2 * math.pi / K
    out = []
    a0, r0 = pts[0]
    out.append(f"{cx + r0 * math.cos(a0):.3f} {cy + r0 * math.sin(a0):.3f} m")
    for i in range(K):
        a0, r0 = pts[i]
        a1, r1 = pts[i + 1]
        k1 = 1.25 if i % 2 else 0.8
        k2 = 0.8 if i % 2 else 1.25
        c1a, c2a = a0 + da / 3, a0 + 2 * da / 3
        out.append(
            f"{cx + r0 * k1 * math.cos(c1a):.3f} {cy + r0 * k1 * math.sin(c1a):.3f} "
            f"{cx + r1 * k2 * math.cos(c2a):.3f} {cy + r1 * k2 * math.sin(c2a):.3f} "
            f"{cx + r1 * math.cos(a1):.3f} {cy + r1 * math.sin(a1):.3f} c")
    out.append("h")
    if pluma:
        tramos = [c.split()[:6] for c in out[1:-1]]
        ini = [out[0].split()[:2]] + [c[4:] for c in tramos[:-1]]  # punto inicial de cada tramo
        i = pluma.r.randrange(K)
        if pluma.si():
            orden = [(tramos[j - 1], ini[j - 1]) for j in range(i, i - K, -1)]
            curvas = [c[2:4] + c[:2] + p for c, p in orden]
        else:
            curvas = tramos[i:] + tramos[:i]
        out = [" ".join(ini[i]) + " m"] + [" ".join(c) + " c" for c in curvas] + ["h"]
    return " ".join(out)


# Función PostScript (tipo 4) evaluada por píxel: (x y) -> (r g b)
PS_FUNC = ("{ 2 copy mul 0.01 mul sin 1 add 2 div 3 1 roll "
           "0.9 mul sin exch 1.3 mul cos add 2 add 4 div dup 1 exch sub }")


# --------------------------------------------------------------------------
# 1. FRACTAL
# --------------------------------------------------------------------------
def fractal_forms(p, profundidad, curvas):
    """Construye la cadena de Form XObjects del fractal y devuelve el id del nivel superior."""
    fn = p.alloc()
    p.stream(fn, "/FunctionType 4 /Domain [0 1000 0 1000] /Range [0 1 0 1 0 1]",
             [p.ps(PS_FUNC)], compress=False)
    sh = p.alloc()
    p.obj_c(sh, f"<< /ShadingType 1 /ColorSpace /DeviceRGB /Domain [0 1000 0 1000] "
                f"/Function {fn} 0 R >>")

    # Máscara de luminancia: sombreado radial
    mfn = p.alloc()
    p.obj_c(mfn, "<< /FunctionType 2 /Domain [0 1] /C0 [1] /C1 [0] /N 1.5 >>")
    msh = p.alloc()
    p.obj_c(msh, f"<< /ShadingType 3 /ColorSpace /DeviceGray /Coords [500 500 0 500 500 520] "
                 f"/Function {mfn} 0 R /Extend [true true] >>")
    mform = p.alloc()
    p.stream(mform, "/Type /XObject /Subtype /Form /BBox [0 0 1000 1000] "
                    "/Group << /S /Transparency /CS /DeviceGray >> "
                    f"/Resources << /Shading << /M {msh} 0 R >> >>", [p.c("/M sh")])

    gs = p.alloc(4)
    p.obj_c(gs + 0, "<< /Type /ExtGState /ca 0.75 /CA 0.75 /BM /Multiply >>")
    p.obj_c(gs + 1, "<< /Type /ExtGState /ca 0.9 /BM /Screen >>")
    p.obj_c(gs + 2, f"<< /Type /ExtGState /BM /Difference /SMask << /Type /Mask /S /Luminosity "
                    f"/G {mform} 0 R >> >>")
    p.obj_c(gs + 3, "<< /Type /ExtGState /ca 0.85 /BM /Luminosity >>")
    gsdict = " ".join(f"/G{i} {gs + i} 0 R" for i in range(4))

    path, path2 = (rosette(curvas, pluma=p.pluma) for _ in range(2))
    leaf = p.alloc()
    p.stream(leaf, "/Type /XObject /Subtype /Form /BBox [0 0 1000 1000] "
                   f"/Resources << /Shading << /Sh0 {sh} 0 R >> >>",
             [p.c(f"q {path} W n /Sh0 sh Q 0.8 w 0.12 0.05 0.25 RG 1 j {path2} S")])

    placements = [("G0", 0.5, 2, 250, 250), ("G1", 0.5, -3, 750, 250),
                  ("G3", 0.5, 4, 250, 750), ("G0", 0.5, -2, 750, 750),
                  ("G2", 0.48, 45, 500, 500)]
    prev = leaf
    for lvl in range(1, profundidad + 1):
        f = p.alloc()
        content = " ".join(f"q /{g} gs {mat(s, d, x, y)} /F Do Q" for g, s, d, x, y in placements)
        p.stream(f, "/Type /XObject /Subtype /Form /BBox [0 0 1000 1000] "
                    "/Group << /S /Transparency /I true /CS /DeviceRGB >> "
                    f"/Resources << /XObject << /F {prev} 0 R >> /ExtGState << {gsdict} >> >>",
                 [p.c(content)])
        prev = f
    return prev


def gen_fractal(out, profundidad=11, curvas=300, pluma=None):
    p = PDF(out, pluma=pluma)
    catalog, pages, page = p.ids(3)
    prev = fractal_forms(p, profundidad, curvas)

    contents, _ = p.contenidos([p.c("q 5 0 0 5 0 0 cm /F Do Q")])
    p.obj(page, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 5000 5000] "
                f"/Group << /S /Transparency /CS /DeviceRGB >> "
                f"/Resources << /XObject << /F {prev} 0 R >> >> /Contents {contents} >>")
    p.obj(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    p.obj(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>")
    size = p.close(catalog)
    hojas = 5 ** profundidad
    print(f"  fractal: profundidad {profundidad} -> {hojas:,} rosetas, "
          f"{hojas * curvas * 2:,} curvas Bézier, "
          f"{sum(5 ** k for k in range(profundidad)):,} grupos de transparencia; "
          f"fichero {human(size)}")


# --------------------------------------------------------------------------
# 2. ABISMO
# --------------------------------------------------------------------------
W_ABISMO = 14400.0


def rect_partido(pl):
    """Un rectángulo de plantilla ({0} {1} una esquina, {3} {4} la opuesta) con sus vértices y uno o dos
    más en mitad de algún lado ({5} y {6}, las coordenadas de los puntos medios)."""
    x, y, x2, y2, xm, ym = "{0:.4f}", "{1:.4f}", "{3:.4f}", "{4:.4f}", "{5:.5f}", "{6:.5f}"
    esquinas = [(x, y), (x2, y), (x2, y2), (x, y2)]
    medios = [(xm, y), (x2, ym), (xm, y2), (x, ym)]
    partidos = set(pl.r.sample(range(4), pl.r.randint(1, 2)))
    v = []
    for k in range(4):
        v.append(esquinas[k])
        if k in partidos:
            v.append(medios[k])
    i = pl.r.randrange(len(v))
    v = v[i:] + v[:i]
    if pl.si():
        v.reverse()
    return [(list(v[0]), "m")] + [(list(q), "l") for q in v[1:]] + [([], "h")]


def edificio_curvo(pl):
    """La plantilla de un edificio (color en {0}-{2}, vértices en {3}-{18}) con algunos lados como
    curvas de Bézier rectas: los puntos de control en los extremos."""
    pts = [(f"{{{k}:.4f}}", f"{{{k + 1}:.4f}}") for k in range(3, 19, 2)]
    ops = [f"{pts[0][0]} {pts[0][1]} m"]
    for k in range(1, 8):
        ops.append(pl.lado(*pts[k - 1], *pts[k]))
    if pl.si():
        ops.append(pl.lado(*pts[7], *pts[0]))  # cerrar con un lado explícito antes de h
    return "{0:.3f} {1:.3f} {2:.3f} rg " + " ".join(ops) + " h f"


def abismo_chunks(L, deep, seed=1, pluma=None):
    rng = np.random.default_rng(seed)
    W = W_ABISMO
    pl = pluma
    c = pl.contenido if pl else lambda t, sobrio=False: t
    fmt_r = "{0:.4f} {1:.4f} {2:.4f} {2:.4f} re\n"
    fmt_b = "{0:.3f} {1:.3f} {2:.3f} rg {3:.4f} {4:.4f} m " + \
        " ".join(f"{{{k}:.4f}} {{{k + 1}:.4f}} l" for k in range(5, 19, 2)) + " h f\n"
    fmt_t = "BT /F1 {0:.5f} Tf {1:.4f} {2:.4f} Td (Z{3}-{4}-{5}) Tj ET\n"
    rs, bs, ts = [fmt_r], [fmt_b], [fmt_t]
    if pl:
        # {3} y {4} son la esquina opuesta, para escribir el rectángulo con sus vértices
        esquinas = ["{0:.4f}", "{1:.4f}", "{2:.4f}", "{2:.4f}", "{3:.4f}", "{4:.4f}"]
        rs = pl.plantillas(60, lambda: pl.escribir(pl.rect(*esquinas), True) + "\n")
        # Y la mitad de las veces, con un vértice más en mitad de uno o dos lados: con la unión redonda,
        # un vértice en una recta no cambia el trazo. {5} y {6} son las coordenadas de los puntos medios.
        rs += pl.plantillas(60, lambda: pl.escribir(rect_partido(pl), True) + "\n")
        bs = pl.plantillas(60, lambda: pl.contenido(edificio_curvo(pl), True) + "\n")
        ts = pl.plantillas(60, lambda: pl.contenido(fmt_t, True) + "\n")
    elegir = pl.r.choice if pl else lambda v: v[0]

    def filas(n):
        return range(n - 1, -1, -1) if pl and pl.si() else range(n)
    yield c("1 J 1 j 0.96 0.95 0.90 rg 0 0 14400 14400 re f", True) + "\n"
    for lvl in range(L + 1):
        n = 2 ** lvl
        s = W / n
        m = s * 0.03
        lw = max(s * 0.004, 0.0005)
        g = 0.15 + 0.6 * lvl / max(L, 1)
        # Todas las manzanas del nivel en UN único path (n*n subpaths)
        yield c(f"{lw:.5f} w {g:.3f} {g * 0.8:.3f} {g * 0.6:.3f} RG", True) + "\n"
        lado = s - 2 * m
        xs = [(x, round(x, 4) + round(lado, 4)) for x in (np.arange(n) * s + m).tolist()]
        for row in filas(n):
            y = row * s + m
            y2 = round(y, 4) + round(lado, 4)
            f = elegir(rs).format
            ym = (round(y, 4) + y2) / 2
            yield "".join([f(x, y, lado, x2, y2, (round(x, 4) + x2) / 2, ym)
                           for x, x2 in (reversed(xs) if pl and pl.si() else xs)])
        yield "S\n"

        if lvl == L:
            # Un edificio (polígono de 8 vértices, relleno) por celda
            ang = np.arange(8) * (np.pi / 4)
            for row in range(n):
                cx = (np.arange(n) + 0.5) * s
                cy = np.full(n, (row + 0.5) * s)
                rad = s * (0.22 + 0.16 * rng.random((n, 8)))
                a = ang[None, :] + rng.normal(0, 0.12, (n, 8))
                px = cx[:, None] + rad * np.cos(a)
                py = cy[:, None] + rad * np.sin(a)
                col = 0.35 + 0.6 * rng.random((n, 3))
                if pl:  # otro vértice inicial y otro sentido: el mismo polígono
                    v = np.roll(np.arange(8), pl.r.randrange(8))[::pl.r.choice((1, -1))]
                    px, py = px[:, v], py[:, v]
                arr = np.empty((n, 19))
                arr[:, :3] = col
                arr[:, 3::2] = px
                arr[:, 4::2] = py
                f = elegir(bs).format
                yield "".join([f(*r) for r in arr.tolist()])

        # Rótulos: uno por celda en todos los niveles
        fs = s * 0.06
        yield c("0.05 0.05 0.1 rg", True) + "\n"
        for row in filas(n):
            y = row * s + m * 2
            f = elegir(ts).format
            yield "".join([f(fs, col * s + m * 2, y, lvl, row, col) for col in range(n)])

    # Cadena de zoom hacia la singularidad
    tx, ty = W * 0.6180339887, W * 0.3819660113
    yield c("0.6 0 0 RG 0.6 0 0 rg", True) + "\n"
    for k in range(L + 1, deep + 1):
        s = W / 2 ** k
        x0 = math.floor(tx / s) * s
        y0 = math.floor(ty / s) * s
        txt = "SINGULARIDAD" if k == deep else f"nivel {k}: celda de {s * 75000 / 72 * 0.0254:.6g} m"
        yield c(f"{s * 0.01:.15f} w {x0:.15f} {y0:.15f} {s:.15f} {s:.15f} re S "
                f"BT /F1 {s * 0.05:.15f} Tf {x0 + s * 0.05:.15f} {y0 + s * 0.05:.15f} Td ({txt}) Tj ET", True) + "\n"


def gen_abismo(out, niveles=10, profundo=32, pluma=None):
    p = PDF(out, pluma=pluma)
    catalog, pages, page = p.ids(3)
    font = p.alloc()
    p.obj(font, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>")
    contents, raw = p.contenidos(abismo_chunks(niveles, profundo, pluma=pluma))
    p.obj(page, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 14400 14400] /UserUnit 75000 "
                f"/Resources << /Font << /F1 {font} 0 R >> >> /Contents {contents} >>")
    p.obj(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    p.obj(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>")
    size = p.close(catalog)
    celdas = sum(4 ** k for k in range(niveles + 1))
    print(f"  abismo: 381 km x 381 km, {celdas:,} manzanas + {celdas:,} rótulos + "
          f"{4 ** niveles:,} edificios; stream de contenido {human(raw)} sin comprimir; "
          f"fichero {human(size)}")


# --------------------------------------------------------------------------
# 3. GIGAPIXEL
# --------------------------------------------------------------------------
def gigapixel_chunks(side, rows=128, seed=2):
    rng = np.random.default_rng(seed)
    X = np.arange(side, dtype=np.float32)
    Xi = np.arange(side)
    t0 = time.time()
    for y0 in range(0, side, rows):
        h = min(rows, side - y0)
        Y = np.arange(y0, y0 + h, dtype=np.float32)[:, None]
        Yi = np.arange(y0, y0 + h)[:, None]
        t = (np.sin(X * 0.00071) * np.cos(Y * 0.00053)
             + 0.5 * np.sin((X + Y) * 0.0031)
             + 0.25 * np.cos((X - Y) * 0.017))
        base = (t + 1.75) / 3.5
        rgb = np.empty((h, side, 3), dtype=np.uint8)
        noise = rng.integers(0, 4, size=(h, side), dtype=np.uint8)
        rgb[..., 0] = (base * 170 + 40).astype(np.uint8) + noise
        rgb[..., 1] = (base * 140 + 60 + 25 * np.sin(Y * 0.0002)).astype(np.uint8) + noise
        rgb[..., 2] = (130 - base * 70).astype(np.uint8) + noise
        streets = ((Xi % 600) < 9)[None, :] | ((Yi % 600) < 9)
        rgb[streets] = 235
        yield rgb.tobytes()
        if (y0 // rows) % 40 == 0:
            pct = 100 * (y0 + h) / side
            el = time.time() - t0
            print(f"    gigapixel {pct:5.1f}%  ({el:.0f}s)", flush=True)


def gen_gigapixel(out, lado=46341, pluma=None):
    p = PDF(out, pluma=pluma)
    catalog, pages, page = p.ids(3)
    img = p.alloc()
    raw, comp = p.stream(img, f"/Type /XObject /Subtype /Image /Width {lado} /Height {lado} "
                              f"/ColorSpace /DeviceRGB /BitsPerComponent 8 /Interpolate true"
                              + (" /Decode [0 1 0 1 0 1]" if pluma and pluma.si() else ""),
                         gigapixel_chunks(lado), level=1)
    pt = lado * 72 / 300  # 300 ppp
    contents, _ = p.contenidos([p.c(f"q {pt:.2f} 0 0 {pt:.2f} 0 0 cm /Im Do Q")])
    p.obj(page, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 {pt:.2f} {pt:.2f}] "
                f"/Resources << /XObject << /Im {img} 0 R >> >> /Contents {contents} >>")
    p.obj(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    p.obj(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>")
    size = p.close(catalog)
    print(f"  gigapixel: {lado:,} x {lado:,} = {lado * lado:,} px "
          f"({'>' if lado * lado > 2 ** 31 else '<='} 2^31), {human(raw)} descomprimida; "
          f"fichero {human(size)}")


# --------------------------------------------------------------------------
# 4. INFINITO
# --------------------------------------------------------------------------
def gen_infinito(out, paginas=1_000_000, marcadores=True, fractal_pagina=5, objstm=2000, seed=3, pluma=None):
    """
    Laberinto de páginas:
      1. Árbol de páginas degenerado: cada nodo /Pages contiene una página y el
         siguiente nodo -> profundidad N.
      2. Todos los diccionarios van comprimidos en object streams repartidos al azar,
         con un xref stream como índice.
      3. /MediaBox, /Rotate y /Resources se heredan de nodos lejanos del árbol
         (/Resources solo existe en la raíz).
      4. Cada página dibuja un fractal (5^fractal_pagina rosetas con transparencias)
         con una transformación distinta.
    """
    rng = np.random.default_rng(seed)
    N = paginas
    n_est = 3 * N + (N // 1000 + 2) + 100  # nodos + páginas + marcadores
    p = PDF(out, objstm=objstm, nbuckets=max(1, n_est // objstm), seed=seed, pluma=pluma)
    catalog = p.alloc()
    font = p.alloc()
    p.obj_c(font, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>")
    top = fractal_forms(p, fractal_pagina, 300)
    res = p.alloc()
    p.obj_c(res, f"<< /XObject << /Fr {top} 0 R >> /Font << /F1 {font} 0 R >> >>")

    nodes = p.alloc(N)      # nodo k: /Kids [página k, nodo k+1]
    base = p.alloc(2 * N)   # páginas y contenidos, alternados
    nodo, pag, cont = range(nodes, nodes + N), range(base, base + 2 * N, 2), range(base + 1, base + 2 * N, 2)
    cuerpo = ("q {0:.6f} {1:.6f} {2:.6f} {0:.6f} {3:.4f} {4:.4f} cm /Fr Do Q "
              "0 0 0 rg BT /F1 {5:.2f} Tf {6:.2f} {7:.2f} Td (Pagina {8} de {9}) Tj ET")
    cuerpos = [cuerpo]
    if pluma:
        # Los números de objeto no dicen nada: hay que seguir las referencias.
        barajar = np.random.default_rng(pluma.r.randrange(2 ** 63))
        nodo = (barajar.permutation(N) + nodes).tolist()
        mezcla = (barajar.permutation(2 * N) + base).tolist()
        pag, cont = mezcla[:N], mezcla[N:]
        cuerpos = pluma.plantillas(300, lambda: pluma.contenido(cuerpo))

    sizes = [(30, 30), (595, 842), (842, 595), (2384, 3370), (14400, 150),
             (150, 14400), (14400, 14400), (200, 200), (612, 792)]
    probs = np.array([4, 30, 15, 8, 4, 4, 3, 6, 26], dtype=float)
    probs /= probs.sum()
    idx = np.arange(N)

    # Tramos heredados: el nodo que define el valor puede estar miles de niveles arriba
    mb_def = rng.random(N) < 1 / 3000
    mb_def[0] = True
    mb_val = rng.choice(len(sizes), size=N, p=probs)
    mb_eff = mb_val[np.maximum.accumulate(np.where(mb_def, idx, 0))]
    rot_def = rng.random(N) < 1 / 5000
    rot_def[0] = True
    rot_val = rng.choice([0, 90, 180, 270], size=N, p=[0.55, 0.15, 0.15, 0.15])
    rot_eff = rot_val[np.maximum.accumulate(np.where(rot_def, idx, 0))]
    # Algunas páginas definen su propio /MediaBox
    own = rng.random(N) < 0.15
    own_val = rng.choice(len(sizes), size=N, p=probs)
    huge = rng.random(N) < 1e-4  # 1 de cada 10.000: página de 381 km
    own |= huge
    own_val[huge] = 6
    eff = np.where(own, own_val, mb_eff)
    ang = rng.uniform(-180, 180, N)
    esc = rng.uniform(0.6, 1.0, N)

    t0 = time.time()
    escribir = pluma.dic_rapido if pluma else lambda pares: ("<< " + " ".join(f"{a} {b}" for a, b in pares) + " >>").encode()
    for k in range(N):
        node, pg, ct = nodo[k], pag[k], cont[k]
        pares = [("/Type", "/Pages"), ("/Kids", f"[{pg} 0 R {nodo[k + 1]} 0 R]" if k < N - 1 else f"[{pg} 0 R]"),
                 ("/Count", str(N - k))]
        if k:
            pares.append(("/Parent", f"{nodo[k - 1]} 0 R"))
        if mb_def[k]:
            w, h = sizes[mb_val[k]]
            pares.append(("/MediaBox", f"[0 0 {w} {h}]"))
        if rot_def[k]:
            pares.append(("/Rotate", str(rot_val[k])))
        if k == 0:
            pares.append(("/Resources", f"{res} 0 R"))
        p.obj_c(node, escribir(pares))

        w, h = sizes[eff[k]]
        pares = [("/Type", "/Page"), ("/Parent", f"{node} 0 R")]
        if own[k]:
            pares.append(("/MediaBox", f"[0 0 {w} {h}]"))
        if huge[k]:
            pares.append(("/UserUnit", "75000"))
        pares.append(("/Contents", f"{ct} 0 R"))
        p.obj_c(pg, escribir(pares))

        m = min(w, h)
        fs = max(m * 0.06, 2)
        texto = pluma.r.choice(cuerpos) if pluma else cuerpo
        c, sn, tx, ty = mat_valores(m / 1000 * esc[k], ang[k], w / 2, h / 2)
        p.small_stream(ct, "", texto.format(c, sn, -sn, tx, ty, fs, w * 0.03, h * 0.03, k + 1, N))
        if k % 100_000 == 0 and k:
            print(f"    infinito {k:,}/{N:,} páginas ({time.time() - t0:.0f}s)", flush=True)

    outl = ""
    if marcadores:
        PER = 1000
        C = math.ceil(N / PER)
        oroot = p.alloc()
        ch = p.alloc(C)
        it = p.alloc(N)
        for c in range(C):
            a, b = c * PER, min(N, (c + 1) * PER)
            prev = f" /Prev {ch + c - 1} 0 R" if c else ""
            nxt = f" /Next {ch + c + 1} 0 R" if c < C - 1 else ""
            p.obj_c(ch + c, f"<< /Title (Capitulo {c + 1}) /Parent {oroot} 0 R{prev}{nxt} "
                            f"/First {it + a} 0 R /Last {it + b - 1} 0 R /Count {-(b - a)} "
                            f"/Dest [{pag[a]} 0 R /Fit] >>")
            for i in range(a, b):
                pares = [("/Title", f"(Pagina {i + 1})"), ("/Parent", f"{ch + c} 0 R")]
                if i > a:
                    pares.append(("/Prev", f"{it + i - 1} 0 R"))
                if i < b - 1:
                    pares.append(("/Next", f"{it + i + 1} 0 R"))
                pares.append(("/Dest", f"[{pag[i]} 0 R /Fit]"))
                p.obj_c(it + i, escribir(pares))
        p.obj_c(oroot, f"<< /Type /Outlines /First {ch} 0 R /Last {ch + C - 1} 0 R /Count {C} >>")
        outl = f" /Outlines {oroot} 0 R /PageMode /UseOutlines"

    p.obj(catalog, f"<< /Type /Catalog /Pages {nodo[0]} 0 R{outl} >>")
    size = p.close(catalog)
    print(f"  infinito: {N:,} páginas en un árbol de profundidad {N:,} ({int(huge.sum())} de 381 km), "
          f"fractal de {5 ** fractal_pagina:,} rosetas por página, "
          f"{'%d marcadores' % N if marcadores else 'sin marcadores'}, "
          f"object streams de {objstm} objetos; fichero {human(size)}")


# --------------------------------------------------------------------------
# 5. MALLA
# --------------------------------------------------------------------------
def mesh_chunks(G, variant, rows=100):
    dt = np.dtype([("x", ">u2"), ("y", ">u2"), ("r", "u1"), ("g", "u1"), ("b", "u1")])
    u = np.linspace(0, 1, G)
    fx, fy = (31, 29) if variant == 0 else (43, 37)
    for j0 in range(0, G, rows):
        v = np.linspace(0, 1, G)[j0:j0 + rows][:, None]
        x = 1000 * u + 160 * np.sin(v * fx + u * 7) + 90 * np.sin(u * 53) * np.cos(v * 41)
        y = 1000 * v + 160 * np.cos(u * fy - v * 5) + 90 * np.sin(v * 47) * np.cos(u * 37)
        a = np.empty(x.shape, dtype=dt)
        a["x"] = np.clip((x + 200) / 1400 * 65535, 0, 65535).astype(np.uint16)
        a["y"] = np.clip((y + 200) / 1400 * 65535, 0, 65535).astype(np.uint16)
        a["r"] = (127.5 + 127.5 * np.sin(u * 40 + v * 13 + variant)).astype(np.uint8)
        a["g"] = (127.5 + 127.5 * np.sin(u * 17 - v * 29 + 2)).astype(np.uint8)
        a["b"] = (127.5 + 127.5 * np.cos(u * 23 * v + v * 11)).astype(np.uint8)
        yield a.tobytes()


def gen_malla(out, rejilla=3000, pluma=None):
    G = rejilla
    p = PDF(out, pluma=pluma)
    catalog, pages, page = p.ids(3)
    # La escala 4 de la página se puede repartir entre la matriz y /Decode.
    k1, k2 = (pluma.r.choice((1, 2, 4)), pluma.r.choice((1, 2, 4))) if pluma else (1, 1)
    e1, e2 = 4 // k1, 4 // k2
    shd = "/ShadingType 5 /ColorSpace /DeviceRGB /BitsPerCoordinate 16 /BitsPerComponent 8 " \
          f"/VerticesPerRow {G}"
    s1, s2 = p.ids(2)
    raw1, _ = p.stream(s1, f"{shd} /Decode [{-200 * k1} {1200 * k1} {-200 * k1} {1200 * k1} 0 1 0 1 0 1]", mesh_chunks(G, 0))
    raw2, _ = p.stream(s2, f"{shd} /Decode [{-200 * k2} {1200 * k2} {-200 * k2} {1200 * k2} 0 1 0 1 0 1]", mesh_chunks(G, 1))
    mform = p.alloc()
    p.stream(mform, "/Type /XObject /Subtype /Form /BBox [0 0 4000 4000] "
                    "/Group << /S /Transparency /CS /DeviceRGB >> "
                    f"/Resources << /Shading << /S1 {s1} 0 R >> >>", [p.c(f"{e1} 0 0 {e1} 0 0 cm /S1 sh")])
    ga, gb = p.ids(2)
    p.obj(ga, "<< /Type /ExtGState /BM /Normal >>")
    p.obj(gb, f"<< /Type /ExtGState /BM /Hue /ca 0.8 /SMask << /Type /Mask /S /Luminosity "
              f"/G {mform} 0 R >> >>")
    contents, _ = p.contenidos([p.c(f"q /GA gs {e1} 0 0 {e1} 0 0 cm /S1 sh Q q /GB gs {e2} 0 0 {e2} 0 0 cm /S2 sh Q")])
    p.obj(page, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 4000 4000] "
                f"/Group << /S /Transparency /CS /DeviceRGB >> "
                f"/Resources << /Shading << /S1 {s1} 0 R /S2 {s2} 0 R >> "
                f"/ExtGState << /GA {ga} 0 R /GB {gb} 0 R >> >> /Contents {contents} >>")
    p.obj(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    p.obj(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>")
    size = p.close(catalog)
    tris = 2 * (G - 1) ** 2
    print(f"  malla: 2 mallas de {G}x{G} vértices = {2 * tris:,} triángulos "
          f"(una se usa también como máscara), {human(raw1 + raw2)} sin comprimir; "
          f"fichero {human(size)}")


# --------------------------------------------------------------------------
# 6. BABEL
# --------------------------------------------------------------------------
def tono(h, v=1.0):
    """Color RGB de tono h (0..1) y brillo v, como operandos PDF."""
    return " ".join(f"{v * (0.5 + 0.5 * math.cos(2 * math.pi * (h - k / 3))):.3f}" for k in range(3))


BABEL_GIROS = (17.0, -29.0)  # giro de cada una de las dos variantes respecto a la celda que las contiene
BABEL_ZOOM = 20        # la página 2 es la 1 ampliada 10^20 veces
BABEL_ORIGEN = (12, 70)  # punto de la celda que queda fijo en todos los niveles: el cielo, junto a la torre
# Zigurat y marco de cada celda de 100x100 (el resto de la celda lo llena el nivel siguiente)
BABEL_TORRE = [(14, 8, 72, 16), (24, 24, 52, 16), (34, 40, 32, 16), (43, 56, 14, 22)]


def babel_tono(k, v):
    return k * 0.17 + v * 0.4


def gen_babel(out, pisos=42, pluma=None):
    """
    Patrones de mosaico anidados: la celda de cada nivel se llena entera con los patrones del
    nivel siguiente (10x10 celdas, giradas) y encima lleva una torre. 100^pisos celdas.
    Cada nivel tiene dos patrones distintos, y cada uno usa los dos del nivel siguiente (uno en
    cada mitad de la celda): dibujar una sola celda por patrón tampoco basta, porque son
    2^pisos caminos. Hay que cortar al bajar del píxel o reutilizar lo ya dibujado.
    Todas las matrices dejan fijo el origen, que está en el centro de la página y, en cada
    nivel, en el cielo de una celda: ahí se puede ampliar sin límite, siempre aparecen torres
    nuevas y el dibujo correcto sigue siendo calculable.
    """
    p = PDF(out, pluma=pluma)
    catalog, pages, page1, page2 = p.ids(4)
    pats = p.alloc(2 * pisos)  # nivel k, variante v -> pats + 2k + v
    ox, oy = BABEL_ORIGEN
    caja = f"{-ox} {-oy} {100 - ox} {100 - oy}"

    def torre():  # las piezas no se solapan: su orden da igual
        return " ".join("%d %d %d %d re" % r for r in
                        (pluma.r.sample(BABEL_TORRE, len(BABEL_TORRE)) if pluma else BABEL_TORRE))

    def patron(num, k, v, matriz):
        # La celda del último nivel es lisa; las demás se llenan con los patrones siguientes.
        if k < pisos - 1:
            res = f"<< /Pattern << /A {pats + 2 * k + 2} 0 R /B {pats + 2 * k + 3} 0 R >> >>"
            mitades = [f"/A scn {-ox} {-oy} 50 100 re f", f"/B scn {50 - ox} {-oy} 50 100 re f"]
            if pluma and pluma.si():
                mitades.reverse()
            fondo = "/Pattern cs " + " ".join(mitades)
        else:
            res = "<< >>"
            fondo = f"1 1 1 rg {-ox} {-oy} 100 100 re f"
        p.stream(num, "/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 2 "
                      f"/BBox [{caja}] /XStep 100 /YStep 100 /Matrix [{matriz}] /Resources {res}",
                 [p.c(f"{fondo} 1 0 0 1 {-ox} {-oy} cm {tono(babel_tono(k, v))} rg {torre()} f "
                      f"{tono(babel_tono(k, v) + 0.5, 0.35)} RG 3 w 1.5 1.5 97 97 re S")])

    for k in range(pisos):
        # Nivel 0: celdas de 60 pt en la página. Los demás: 1/10 de la celda que los contiene.
        for v, giro in enumerate(BABEL_GIROS):
            a = math.radians(giro)
            c, s = math.cos(a) / 10, math.sin(a) / 10
            patron(pats + 2 * k + v, k, v,
                   "0.6 0 0 0.6 0 0" if k == 0 else f"{c:.17f} {s:.17f} {-s:.17f} {c:.17f} 0 0")
    cerca = p.alloc()
    e = f"6{'0' * (BABEL_ZOOM - 1)}.0"  # con punto: un entero así desborda el máximo de la especificación
    patron(cerca, 0, 0, f"{e} 0 0 {e} 0 0")

    for pg, pat in ((page1, pats), (page2, cerca)):
        contents, _ = p.contenidos([p.c("/Pattern cs /P scn -300 -300 600 600 re f")])
        p.obj(pg, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [-300 -300 300 300] "
                  f"/Resources << /Pattern << /P {pat} 0 R >> >> /Contents {contents} >>")
    p.obj(pages, f"<< /Type /Pages /Kids [{page1} 0 R {page2} 0 R] /Count 2 >>")
    p.obj(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>")
    size = p.close(catalog)
    print(f"  babel: {pisos} niveles de patrones anidados -> 10^{2 * pisos} celdas; las últimas miden "
          f"{60 / 10 ** (pisos - 1) * 0.0254 / 72:.1e} m (longitud de Planck: 1.6e-35 m); "
          f"la página 2 amplía la 1 10^{BABEL_ZOOM} veces; fichero {human(size)}")


# --------------------------------------------------------------------------
# 7. ORACULO
# --------------------------------------------------------------------------
ORACULO_DOM = (-2.1, 0.7, -1.4, 1.4)
# Pila: cx cy n zx zy. Si |z|^2 < 4: z = z^2 + c, n = n + 1.
ORACULO_PASO = ("2 copy dup mul exch dup mul add 4 lt {2 copy mul 2 mul 3 1 roll dup mul exch dup mul "
                "exch sub 4 index add exch 3 index add 3 -1 roll 1 add 3 1 roll} if\n")


def gen_oraculo(out, iteraciones=10_000, pluma=None):
    """
    Conjunto de Mandelbrot calculado por el propio PDF: un sombreado tipo 1 cuya función
    PostScript (tipo 4, un lenguaje sin bucles) lleva desenrolladas todas las iteraciones.
    """
    size, raw, ops = mandelbrot_pdf(out, ORACULO_DOM, iteraciones, pluma)
    print(f"  oraculo: función PostScript de {iteraciones:,} iteraciones y {ops:,} operadores "
          f"({human(raw)} sin comprimir) que se evalúa en cada píxel; fichero {human(size)}")


def mandelbrot_pdf(out, dominio, iteraciones, pluma, trampa=None, desde=0):
    """Página de 1000 x 1000 con el sombreado de Mandelbrot. Con `trampa`, cada iteración desde la
    número `desde` (contando desde 0) lleva además ese código detrás del paso."""
    p = PDF(out, pluma=pluma)
    catalog, pages, page = p.ids(3)
    x0, x1, y0, y1 = dominio
    fn = p.alloc()

    # Con pluma, cada iteración sale de una de ocho formas equivalentes del mismo paso. Pocos cambios
    # en cada una, porque casi todos añaden operadores y la dificultad no debe depender de la semilla.
    pasos = [p.ps(ORACULO_PASO, 0.1) + "\n" for _ in range(8)] if pluma else [ORACULO_PASO]
    con_trampa = []
    if trampa:
        con_trampa = ([p.ps(ORACULO_PASO + trampa, 0.1) + "\n" for _ in range(8)] if pluma
                      else [ORACULO_PASO + trampa])
    # Tramos de como mucho 1000 iteraciones, cada uno con sus formas posibles.
    tramos = [(i, min(i + 1000, desde if trampa else iteraciones), pasos)
              for i in range(0, desde if trampa else iteraciones, 1000)]
    if trampa:
        tramos += [(i, min(i + 1000, iteraciones), con_trampa) for i in range(desde, iteraciones, 1000)]
    ops = 0

    def codigo():
        nonlocal ops
        yield "{ 0 0 0\n"
        for a, b, formas in tramos:
            n = b - a
            trozo = "".join(pluma.r.choices(formas, k=n)) if pluma else formas[0] * n
            ops += len(trozo.replace("{", " ").replace("}", " ").split())
            yield trozo
        yield (f"pop pop 3 1 roll pop pop dup {iteraciones} ge {{pop 0 0 0}} "
               "{sqrt 40 mul dup sin 1 add 2 div exch dup 50 add sin 1 add 2 div exch 110 add sin 1 add 2 div} ifelse }")
    raw, _ = p.stream(fn, f"/FunctionType 4 /Domain [{x0} {x1} {y0} {y1}] /Range [0 1 0 1 0 1]", codigo(), level=9)
    sh = p.alloc()
    e = 1000 / (x1 - x0)
    p.obj(sh, f"<< /ShadingType 1 /ColorSpace /DeviceRGB /Domain [{x0} {x1} {y0} {y1}] "
              f"/Matrix [{e:.10f} 0 0 {e:.10f} {-x0 * e:.10f} {-y0 * e:.10f}] /Function {fn} 0 R >>")
    contents, _ = p.contenidos([p.c("/Sh sh")])
    p.obj(page, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 1000 1000] "
                f"/Resources << /Shading << /Sh {sh} 0 R >> >> /Contents {contents} >>")
    p.obj(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    p.obj(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>")
    return p.close(catalog), raw, ops


# --------------------------------------------------------------------------
# 10. FIRMAMENTO
# --------------------------------------------------------------------------
# El oráculo con trampas: desde la iteración FIRMAMENTO_DESDE, una órbita que cae en una de las
# trampas diminutas de una retícula (sin(K x) sin(K y) > U, en grados) sale con zx = 100 y queda
# coloreada por su iteración. Dentro del cardioide las órbitas convergen a un punto fijo; si cae en
# una trampa, el píxel es una estrella en medio del negro. Quien rellene el interior de un bloque
# porque todo su borde llega al tope de iteraciones (Mariani-Silver) pierde las estrellas.
FIRMAMENTO_DOM = (-0.8, 0.4, -0.6, 0.6)
FIRMAMENTO_K, FIRMAMENTO_U, FIRMAMENTO_DESDE = 16000, 0.85, 400
# Pila: cx cy n zx zy. Si z cae en una trampa: zx = 100 (deja de iterar y n no crece).
FIRMAMENTO_TRAMPA = (f"2 copy {FIRMAMENTO_K} mul sin exch {FIRMAMENTO_K} mul sin mul {FIRMAMENTO_U} gt "
                     "{exch pop 100 exch} if\n")


def gen_firmamento(out, iteraciones=10_000, pluma=None):
    """
    El oráculo encuadrado en el cardioide, con una retícula de trampas que solo se activan después de
    FIRMAMENTO_DESDE iteraciones: un cielo de estrellas dentro del negro.
    """
    size, raw, ops = mandelbrot_pdf(out, FIRMAMENTO_DOM, iteraciones, pluma,
                                    FIRMAMENTO_TRAMPA, FIRMAMENTO_DESDE)
    print(f"  firmamento: función PostScript de {iteraciones:,} iteraciones, con trampas desde la "
          f"{FIRMAMENTO_DESDE}, y {ops:,} operadores ({human(raw)} sin comprimir); fichero {human(size)}")


# --------------------------------------------------------------------------
# 8. GUIONES
# --------------------------------------------------------------------------
GUIONES_FAMILIAS = [(0, "0 0.55 0.8"), (60, "0.85 0.1 0.45"), (120, "0.95 0.75 0")]


def guiones_tinta(i, n, fam):
    """Fracción pintada de la línea i de n: es el tono que debe verse en esa franja."""
    return 0.5 + 0.45 * math.sin(2 * math.pi * (i / n) * (3 + 2 * fam))


def gen_guiones(out, lineas=1000, periodo=2e-6, pluma=None):
    """
    Tres familias de líneas gruesas que tapizan la página, discontinuas con un periodo de
    millonésimas de punto. Lo que se ve es la proporción de guion y hueco de cada línea.
    """
    p = PDF(out, pluma=pluma)
    catalog, pages, page = p.ids(3)
    W, L = W_ABISMO, W_ABISMO * 1.5
    n = lineas // len(GUIONES_FAMILIAS)
    ops = ["0 J"]
    for f, (ang, color) in enumerate(GUIONES_FAMILIAS):
        a = math.radians(ang)
        c, s = math.cos(a), math.sin(a)
        ancho = L / n
        ops.append(f"q {c:.10f} {s:.10f} {-s:.10f} {c:.10f} {W / 2:g} {W / 2:g} cm {color} RG {ancho:.4f} w")
        # Las líneas de una familia no se solapan y son del mismo color: su orden da igual.
        for i in (pluma.r.sample(range(n), n) if pluma else range(n)):
            y = -L / 2 + (i + 0.5) * ancho
            on = periodo * guiones_tinta(i, n, f)
            ops.append(f"[{on:.12f} {periodo - on:.12f}] 0 d {-L / 2:g} {y:.4f} m {L / 2:g} {y:.4f} l S")
        ops.append("Q")
    contents, _ = p.contenidos([p.c("\n".join(ops))])
    p.obj(page, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 {W:g} {W:g}] "
                f"/Resources << >> /Contents {contents} >>")
    p.obj(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    p.obj(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>")
    size = p.close(catalog)
    print(f"  guiones: {n * len(GUIONES_FAMILIAS)} líneas con {n * len(GUIONES_FAMILIAS) * L / periodo:.1e} guiones "
          f"de ~{periodo / 2:g} pt; fichero {human(size)}")


# --------------------------------------------------------------------------
# 9. OVILLO
# --------------------------------------------------------------------------
OVILLO_MULT = 7        # la aguja sale del ángulo t y llega al 7t: su envolvente es una epicicloide
OVILLO_ANCHO = 0.06    # grosor de la base de cada aguja, en puntos, en una página de 14400
CURVAS_OVILLO = 0.1    # con la Pluma, fracción de lados del ovillo escritos como Bézier rectas


def ovillo_agujas(n):
    """Vértices (n, 3, 2) de n triángulos finísimos que cruzan el círculo de lado a lado."""
    t = (np.arange(n) + 0.5) * 2 * math.pi / n
    R, C = W_ABISMO * 0.48, W_ABISMO / 2
    a = np.stack([np.cos(t), np.sin(t)], 1) * R
    b = np.stack([np.cos(OVILLO_MULT * t), np.sin(OVILLO_MULT * t)], 1) * R
    d = b - a
    largo = np.maximum(np.hypot(d[:, 0], d[:, 1]), 1e-9)[:, None]
    normal = np.stack([-d[:, 1], d[:, 0]], 1) / largo * OVILLO_ANCHO / 2
    return np.stack([a - normal, b, a + normal], 1) + C


def ovillo_puentes(v, pl, trozo=2000):
    """
    Las mismas agujas, escritas de forma que no parezcan agujas. Cientos de agujas seguidas van en un
    único subpath: de la primera se pasa a la siguiente por un puente, y al final se vuelve por los
    mismos puentes, al revés. Un tramo recorrido en los dos sentidos no encierra área ni cambia el
    número de vueltas, así que con la regla no nula no pinta nada. Además, algunos lados (un 3 %) son
    curvas de Bézier con los puntos de control en los extremos: rectas. El path es el mismo; solo deja
    de tener un subpath de tres vértices por aguja. (Un vértice más en mitad de un lado también sería el
    mismo path, pero no se usa: con agujas de 0,004 px, MuPDF redondea cada arista a su rejilla de
    muestreo y un vértice de más le cambia el dibujo.)

    Los puentes son dos aristas más por aguja, aunque cortas: cuestan algo más (MuPDF +9 %, Xpdf +19 %,
    pdf.js nada). Con un vértice inicial al azar en cada aguja cruzaban media página y MuPDF, pdf.js y
    Xpdf pasaban de 5 min; Poppler y Xpdf se quedaban sin memoria.
    """
    vr = np.round(v, 4)
    s = np.char.mod("%.4f", vr).tolist()
    n, r = len(vr), pl.r
    sal, i = [], 0
    while i < n:
        k = r.randint(400, 1600)  # de 200 a 800 subpaths en total, en vez de uno por aguja
        inicios, ant = [], None
        for t in range(i, min(n, i + k)):
            if ant is None:
                g = r.randrange(3)  # vértice inicial: el sentido no cambia
            else:
                # El puente va al vértice más cercano de la aguja siguiente, que está casi al lado: una
                # arista corta. Con uno al azar cruzaría media página y costaría tanto como una aguja.
                g = int(np.argmin(((vr[t] - ant) ** 2).sum(axis=1)))
            P = [s[t][(g + q) % 3] for q in range(3)]
            ant = vr[t][g]
            if inicios:
                sal.append(f"{P[0][0]} {P[0][1]} l")  # el puente, también con l a la vuelta: se anulan
            else:
                sal.append(f"{P[0][0]} {P[0][1]} m")
            inicios.append(P[0])
            for q in range(3):
                if r.random() < CURVAS_OVILLO:
                    sal.append(pl.lado(*P[q], *P[(q + 1) % 3]))
                else:
                    sal.append(f"{P[(q + 1) % 3][0]} {P[(q + 1) % 3][1]} l")
            if len(sal) >= 6 * trozo:
                yield "\n".join(sal) + "\n"
                sal = []
        sal += [f"{x} {y} l" for x, y in reversed(inicios[:-1])]
        sal.append("h")
        i += k
    yield "\n".join(sal) + "\n"


def gen_ovillo(out, agujas=333_334, pluma=None):
    """Un único path relleno con un millón de aristas que cruzan la página y se cortan entre sí."""
    p = PDF(out, pluma=pluma)
    catalog, pages, page = p.ids(3)
    v = ovillo_agujas(agujas)
    fmt = "{0:.4f} {1:.4f} m {2:.4f} {3:.4f} l {4:.4f} {5:.4f} l h\n"
    paso = 20_000
    if pluma:
        # Otra aguja y otro vértice inicial, y quizá el otro sentido, pero el mismo en todas: si no,
        # con la regla de relleno no nula unas agujas borrarían a otras.
        v = np.roll(v, pluma.r.randrange(agujas), axis=0)
        if pluma.si():
            v = v[::-1]
        if pluma.si():
            v = v[:, ::-1]

    def trozos():
        yield (pluma.contenido("0.1 0.1 0.35 rg", True) if pluma else "0.1 0.1 0.35 rg") + "\n"
        if pluma:
            yield from ovillo_puentes(v, pluma)
        else:
            for i in range(0, agujas, paso):
                yield "".join([fmt.format(*r) for r in v[i:i + paso].reshape(-1, 6).tolist()])
        yield "f\n"
    contents, raw = p.contenidos(trozos())
    p.obj(page, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 14400 14400] "
                f"/Resources << >> /Contents {contents} >>")
    p.obj(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    p.obj(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>")
    size = p.close(catalog)
    print(f"  ovillo: un path de {3 * agujas:,} aristas que cruzan la página; "
          f"{human(raw)} sin comprimir; fichero {human(size)}")


# --------------------------------------------------------------------------
# 11. ENIGMA
# --------------------------------------------------------------------------
# Cada píxel cifra sus coordenadas enteras con una red de Feistel: (x, y) -> (y, (x + y² + k) mod p), con
# una clave k distinta en cada ronda. Solo enteros por debajo de 2^24, así que el resultado es exacto
# incluso en float32. Es una biyección: no hay ciclos que detectar ni órbitas que se junten; las claves
# cambian en cada ronda, así que no hay bloques repetidos; y el color de un píxel no se parece al de su
# vecino, así que no se puede interpolar. Solo queda calcularlo todo.
ENIGMA_P = 4093
ENIGMA_RONDAS = 100_000
ENIGMA_MARCA = "77777"  # hueco para la clave en las plantillas de la ronda
# Pila: x y. Deja: y (x + y² + k) mod p.
ENIGMA_RONDA = f"dup dup mul {ENIGMA_MARCA} add 3 -1 roll add {ENIGMA_P} mod\n"


def enigma_claves(rondas):
    """Las claves de cada ronda. No dependen de la semilla: el dibujo tiene que ser siempre el mismo."""
    r = random.Random("enigma")
    return [r.randrange(ENIGMA_P) for _ in range(rondas)]


def gen_enigma(out, rondas=ENIGMA_RONDAS, pluma=None):
    """Sombreado tipo 1 de 1000 x 1000 cuya función cifra las coordenadas del píxel con `rondas` rondas."""
    p = PDF(out, pluma=pluma)
    catalog, pages, page = p.ids(3)
    fn = p.alloc()
    formas = [p.ps(ENIGMA_RONDA, 0.1) + "\n" for _ in range(8)] if pluma else [ENIGMA_RONDA]
    assert all(f.count(ENIGMA_MARCA) == 1 for f in formas)
    claves = enigma_claves(rondas)
    ops = 0

    def codigo():
        nonlocal ops
        yield "{ " + p.ps("cvi exch cvi exch") + "\n"
        for i in range(0, rondas, 1000):
            ks = claves[i:i + 1000]
            elegidas = pluma.r.choices(formas, k=len(ks)) if pluma else formas * len(ks)
            trozo = "".join(f.replace(ENIGMA_MARCA, str(k)) for f, k in zip(elegidas, ks))
            ops += len(trozo.split())
            yield trozo
        m = ENIGMA_P - 1
        yield p.ps(f"exch {m} div exch {m} div 1 2 index sub") + " }"
    raw, _ = p.stream(fn, "/FunctionType 4 /Domain [0 1000 0 1000] /Range [0 1 0 1 0 1]", codigo(), level=9)
    sh = p.alloc()
    p.obj(sh, f"<< /ShadingType 1 /ColorSpace /DeviceRGB /Domain [0 1000 0 1000] /Function {fn} 0 R >>")
    contents, _ = p.contenidos([p.c("/Sh sh")])
    p.obj(page, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 1000 1000] "
                f"/Resources << /Shading << /Sh {sh} 0 R >> >> /Contents {contents} >>")
    p.obj(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    p.obj(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>")
    size = p.close(catalog)
    print(f"  enigma: función PostScript de {rondas:,} rondas de Feistel y {ops:,} operadores "
          f"({human(raw)} sin comprimir) que se evalúa en cada píxel; fichero {human(size)}")


# --------------------------------------------------------------------------
# 12. CEBOLLA
# --------------------------------------------------------------------------
# 100.000 recortes circulares seguidos, sin q ni Q: el recorte es la intersección de todos los anteriores.
# Después de cada uno se pinta la página entera de otro color, que solo cae en lo que queda. Los círculos
# dan CEBOLLA_VUELTAS vueltas, de CEBOLLA_PASOS en CEBOLLA_PASOS: el centro gira alrededor de un punto que
# se desplaza, y el radio encoge de vuelta en vuelta. Cada vuelta deja una capa de la cebolla.
CEBOLLA_VUELTAS, CEBOLLA_PASOS = 50, 2000


def cebolla_vueltas(vueltas=CEBOLLA_VUELTAS):
    """Por vuelta: centro del giro (ox, oy), radio r de los círculos, radio rho del giro y ángulo inicial."""
    t = np.arange(vueltas, dtype=float)
    f = t / max(vueltas - 1, 1)
    ox = 500 + 30 * np.sin(0.25 * t)
    oy = 500 + 30 * np.cos(0.17 * t)
    r = 470 - 420 * f ** 0.85
    rho = 16 - 8 * f
    theta0 = t * 2.399963229728653  # ángulo áureo
    return ox, oy, r, rho, theta0


def cebolla_colores(vueltas=CEBOLLA_VUELTAS, pasos=CEBOLLA_PASOS):
    """Color de cada nivel: el tono cambia de vuelta en vuelta, y el brillo ondula dentro de cada una."""
    t, k = np.divmod(np.arange(vueltas * pasos), pasos)
    h = 0.9 * t / vueltas
    v = 0.72 + 0.28 * np.cos(2 * np.pi * 3 * k / pasos)
    return np.round(np.stack([v * (0.5 + 0.5 * np.cos(2 * np.pi * (h - c / 3))) for c in range(3)], 1), 3)


def gen_cebolla(out, vueltas=CEBOLLA_VUELTAS, pluma=None):
    p = PDF(out, pluma=pluma)
    catalog, pages, page = p.ids(3)
    ox, oy, r, rho, theta0 = cebolla_vueltas(vueltas)
    colores = cebolla_colores(vueltas)
    h = 4 / 3 * math.tan(math.pi / 16)  # Bézier de un octavo de círculo
    fmt = ("{0:.3f} {1:.3f} m " + "".join(f"{{{2 + 6 * i}:.3f}} {{{3 + 6 * i}:.3f}} {{{4 + 6 * i}:.3f}} "
                                          f"{{{5 + 6 * i}:.3f}} {{{6 + 6 * i}:.3f}} {{{7 + 6 * i}:.3f}} c "
                                          for i in range(8))
           + "W n {50:.3f} {51:.3f} {52:.3f} rg 0 0 1000 1000 re f\n")
    fmts = pluma.plantillas(60, lambda: pluma.contenido(fmt, True) + "\n") if pluma else [fmt]

    def trozos():
        for t in range(vueltas):
            for k0 in range(0, CEBOLLA_PASOS, 250):
                k = np.arange(k0, k0 + 250)
                th = theta0[t] + 2 * np.pi * k / CEBOLLA_PASOS
                cx, cy = ox[t] + rho[t] * np.cos(th), oy[t] + rho[t] * np.sin(th)
                # Por dónde empieza el círculo y en qué sentido va: con un círculo solo, da igual.
                ini, sen = (pluma.r.randrange(8), pluma.r.choice((1, -1))) if pluma else (0, 1)
                a = (ini + sen * np.arange(9)) * np.pi / 4
                ca, sa = np.cos(a), np.sin(a)
                R = r[t]
                P = np.stack([cx[:, None] + R * ca, cy[:, None] + R * sa], 2)          # (n, 9, 2)
                T = np.stack([-sa, ca], 1) * (sen * h * R)                              # (9, 2)
                c1, c2 = P[:, :-1] + T[:-1], P[:, 1:] - T[1:]
                arcos = np.concatenate([c1, c2, P[:, 1:]], 2)                           # (n, 8, 6)
                filas = np.concatenate([P[:, 0], arcos.reshape(-1, 48), colores[t * CEBOLLA_PASOS + k]], 1)
                f = (pluma.r.choice(fmts) if pluma else fmt).format
                yield "".join([f(*fila) for fila in filas.tolist()])
    contents, raw = p.contenidos(trozos())
    p.obj(page, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 1000 1000] "
                f"/Resources << >> /Contents {contents} >>")
    p.obj(pages, f"<< /Type /Pages /Kids [{page} 0 R] /Count 1 >>")
    p.obj(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>")
    size = p.close(catalog)
    print(f"  cebolla: {vueltas * CEBOLLA_PASOS:,} recortes circulares seguidos, cada uno con la página entera "
          f"pintada debajo; {human(raw)} sin comprimir; fichero {human(size)}")


# --------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("monstruo", choices=["fractal", "abismo", "gigapixel", "infinito", "malla",
                                         "babel", "oraculo", "firmamento", "enigma", "guiones", "ovillo",
                                         "cebolla", "todos"])
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "out"))
    ap.add_argument("--sufijo", default="")
    ap.add_argument("--profundidad", type=int, default=11, help="fractal: niveles (coste 5^n)")
    ap.add_argument("--curvas", type=int, default=300, help="fractal: curvas por roseta")
    ap.add_argument("--niveles", type=int, default=10, help="abismo: niveles del quadtree (4^n celdas)")
    ap.add_argument("--profundo", type=int, default=32, help="abismo: nivel de la cadena de zoom")
    ap.add_argument("--lado", type=int, default=46341, help="gigapixel: lado en píxeles")
    ap.add_argument("--paginas", type=int, default=1_000_000, help="infinito: número de páginas")
    ap.add_argument("--sin-marcadores", action="store_true", help="infinito: no generar índice")
    ap.add_argument("--fractal-pagina", type=int, default=5, help="infinito: profundidad del fractal de cada página")
    ap.add_argument("--objstm", type=int, default=2000, help="infinito: objetos por object stream")
    ap.add_argument("--rejilla", type=int, default=3000, help="malla: vértices por lado")
    ap.add_argument("--pisos", type=int, default=42, help="babel: patrones anidados (100^n celdas)")
    ap.add_argument("--iteraciones", type=int, default=10_000, help="oraculo y firmamento: iteraciones de la función")
    ap.add_argument("--lineas", type=int, default=1000, help="guiones: número de líneas")
    ap.add_argument("--periodo", type=float, default=2e-6, help="guiones: guion + hueco, en puntos")
    ap.add_argument("--agujas", type=int, default=333_334, help="ovillo: triángulos (3 aristas cada uno)")
    ap.add_argument("--rondas", type=int, default=ENIGMA_RONDAS, help="enigma: rondas de Feistel")
    ap.add_argument("--vueltas", type=int, default=CEBOLLA_VUELTAS, help=f"cebolla: vueltas de {CEBOLLA_PASOS} recortes")
    ap.add_argument("--semilla", type=int, help="cómo se escriben los PDFs (por defecto, una nueva al azar)")
    a = ap.parse_args()
    semilla = secrets.randbelow(10 ** 9) if a.semilla is None else a.semilla
    print(f"Semilla {semilla} (para repetirlos: --semilla {semilla})")
    os.makedirs(a.out, exist_ok=True)

    todo = ["fractal", "babel", "oraculo", "firmamento", "enigma", "guiones", "ovillo", "cebolla", "abismo",
            "malla", "infinito", "gigapixel"] if a.monstruo == "todos" else [a.monstruo]
    for m in todo:
        path = os.path.join(a.out, f"singularidad_{m}{a.sufijo}.pdf")
        print(f"Generando {path} ...", flush=True)
        t = time.time()
        pluma = Pluma(semilla, m)
        if m == "fractal":
            gen_fractal(path, a.profundidad, a.curvas, pluma)
        elif m == "abismo":
            gen_abismo(path, a.niveles, a.profundo, pluma=pluma)
        elif m == "gigapixel":
            gen_gigapixel(path, a.lado, pluma=pluma)
        elif m == "infinito":
            gen_infinito(path, a.paginas, not a.sin_marcadores, a.fractal_pagina, a.objstm, pluma=pluma)
        elif m == "malla":
            gen_malla(path, a.rejilla, pluma=pluma)
        elif m == "babel":
            gen_babel(path, a.pisos, pluma=pluma)
        elif m == "oraculo":
            gen_oraculo(path, a.iteraciones, pluma=pluma)
        elif m == "firmamento":
            gen_firmamento(path, a.iteraciones, pluma=pluma)
        elif m == "enigma":
            gen_enigma(path, a.rondas, pluma=pluma)
        elif m == "cebolla":
            gen_cebolla(path, a.vueltas, pluma=pluma)
        elif m == "guiones":
            gen_guiones(path, a.lineas, a.periodo, pluma=pluma)
        elif m == "ovillo":
            gen_ovillo(path, a.agujas, pluma=pluma)
        print(f"  ({time.time() - t:.1f}s)", flush=True)


if __name__ == "__main__":
    main()
