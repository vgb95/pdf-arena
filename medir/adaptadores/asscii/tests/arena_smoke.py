"""Exercise the ten covers in a separate Arena workspace. No official verdicts."""
import argparse
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[4]
CASES = {
    'fractal': ['--profundidad', '2'],
    'gigapixel': ['--lado', '4096'],
    'abismo': ['--niveles', '4'],
    'malla': ['--rejilla', '100'],
    'infinito': ['--paginas', '128', '--fractal-pagina', '2'],
    'babel': ['--pisos', '3'],
    'oraculo': ['--iteraciones', '100'],
    'firmamento': ['--iteraciones', '450'],
    'guiones': [],
    'ovillo': ['--agujas', '18000'],
}


def chunk(kind, data):
    return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))


def png(ppm, dest):
    """Lossless packaging of the actual P6 data, without any change to RGB."""
    magic, dims, maxval, rgb = ppm.read_bytes().split(b'\n', 3)
    w, h = map(int, dims.split())
    if (magic, maxval) != (b'P6', b'255') or max(w, h) != 1000 or len(rgb) != 3*w*h:
        raise ValueError(f'Unexpected PPM: {ppm}')
    rows = b''.join(b'\0' + rgb[i:i+3*w] for i in range(0, len(rgb), 3*w))
    dest.write_bytes(b'\x89PNG\r\n\x1a\n' +
                     chunk(b'IHDR', struct.pack('>2I5B', w, h, 8, 2, 0, 0, 0)) +
                     chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path, help='new directory for the isolated run')
    args = parser.parse_args()
    lab = args.directory.resolve()
    lab.mkdir(parents=True, exist_ok=False)
    for folder in ('medir', 'lectores/bin', 'out', 'captures'):
        (lab / folder).mkdir(parents=True)
    for file in ('medir/arena.py', 'lectores/bin/asscii'):
        shutil.copy2(ROOT / file, lab / file)

    for name, options in CASES.items():
        subprocess.run([sys.executable, ROOT/'generar.py', name, *options, '--semilla', '764228',
                        '--out', lab/'out'], cwd=lab, check=True, timeout=40)
    subprocess.run([sys.executable, 'medir/arena.py', 'medir', '--lectores', 'asscii', '--pdfs',
                    *CASES, '--sesiones', 'portada', '--limite', '15'],
                   cwd=lab, check=True, timeout=200)
    entries = [json.loads(line) for line in (lab/'medir/resultados.jsonl').read_text().splitlines()]
    passed = set()
    for entry in entries:
        name = entry['pdf']
        if entry['estado'] != 'ok' or any(step.get('uniforme') for step in entry['pasos']):
            continue
        ppm = lab/f'out/medidas/asscii_{name}_p1.ppm'
        local = lab/f'out/{name}.ppm'
        txt = lab/f'captures/{name}.txt'
        subprocess.run(['lectores/bin/asscii', f'out/singularidad_{name}.pdf',
                        '--output', txt, '--ppm', local], cwd=lab, check=True, timeout=20)
        data = txt.read_bytes()
        if not data.strip() or any(b != 10 and not 32 <= b <= 126 for b in data):
            raise ValueError(f'Invalid ASCII: {name}')
        if ppm.read_bytes() != local.read_bytes():
            raise ValueError(f'CLI and Arena disagree: {name}')
        png(ppm, lab/f'captures/{name}.png')
        passed.add(name)
    print(f'{len(passed)}/{len(CASES)} non-uniform covers with identical PPM data')
    if passed != set(CASES):
        raise SystemExit('Missing or failed: ' + ', '.join(sorted(set(CASES)-passed)))


if __name__ == '__main__':
    main()
