import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
import zlib

from pdf import demo, pdf, stream, write_objects

HERE = Path(__file__).resolve().parent
BIN = Path(os.environ.get('ASSCII', HERE.parents[3] / 'lectores/bin/asscii')).resolve()
DRAW = b'q 400 0 0 200 0 0 cm /Im Do Q'


def image(w, h, raw, rgb=False, parms=b''):
    cs = b'RGB' if rgb else b'Gray'
    return stream(zlib.compress(raw), b'/Subtype /Image /Width %d /Height %d '
                  b'/BitsPerComponent 8 /ColorSpace /Device%s /Filter /FlateDecode '
                  % (w, h, cs) + parms)


class Engine(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.path = self.root / 'in.pdf'

    def call(self, *args, error=False, keys=None):
        p = subprocess.run([BIN, self.path, *map(str, args)], input=keys,
                           capture_output=True, timeout=10, cwd=self.root)
        self.assertEqual(p.returncode != 0, error, p.stderr + p.stdout[:150])
        self.assertGreaterEqual(p.returncode, 0)
        self.assertRegex(p.stdout, rb'\A[ -~\n]*\Z')
        return p.stdout

    def test_large_page_tree(self):
        # Two branches with distinct inherited geometry. Each leaf is indirect.
        n = 4100
        text = b'BT /F 16.6667 Tf 40 145 Td (INHERITED) Tj ET'
        pdf(self.path, [text], rotate=90)
        expected = self.call()
        objects = [b'<< /Type /Catalog /Pages 2 0 R >>',
                   b'<< /Type /Pages /Count 8200 /Kids [3 0 R 4 0 R] /MediaBox [0 0 400 200] '
                   b'/Resources << /Font << /F 5 0 R >> >> >>',
                   None, None, b'<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>', stream(text)]
        for parent, angle in [(3, 0), (4, 90)]:
            start = len(objects) + 1
            kids = b' '.join(b'%d 0 R' % i for i in range(start, start + n))
            objects[parent-1] = (b'<< /Type /Pages /Parent 2 0 R /Count 4100 /Rotate %d /Kids [%s] >>'
                                 % (angle, kids))
            objects.extend([b'<< /Type /Page /Parent %d 0 R /Contents 6 0 R >>' % parent] * n)
        write_objects(self.path, objects)
        self.assertIn(b'I N H E R I T E D', self.call('--page', n))
        self.assertEqual(self.call('--page', 2*n), expected)
        objects[3] = b'<< /Type /Pages /Count 4100 /Kids [4 0 R] >>'
        write_objects(self.path, objects)
        self.assertIn(b'cycle in page tree', self.call(1000, 'bad', 2*n, error=True))

    def test_demo_pages_presets(self):
        pdf(self.path, [demo, b''])
        for i, name in enumerate(['potato','standard','hd','ultra-hd','cinematic']):
            data = self.call('--preset', name)
            self.assertEqual(len(data.splitlines()), 10 << i)
            self.assertTrue(all(len(line) == 40 << i for line in data.splitlines()))
            for c in b'/\\-|+@':
                self.assertIn(c, data)
        self.assertIn(b'ASSCII PDF Engine', self.call('--preset', 'potato'))
        self.assertFalse(self.call('--page', 2).strip())
        self.call('--page', 3, error=True)
        self.assertEqual(self.call('--interactive', keys=b'n\nq\n'),
                         self.call() + self.call('--page', 2))

    def test_text(self):
        pdf(self.path, [b'BT /F 8.33333 Tf 10 100 Td (Espa\\361a \\341 \\223Si\\224\\227) Tj ET',
                        b'BT /F 1 Tf 10 100 Td (too many letters) Tj ET'])
        self.assertIn(b'Espana a "Si"-', self.call())
        self.assertIn(b'?', self.call('--page', 2))

    def test_reflow(self):
        pdf(self.path, [b'BT /F 8 Tf 10 150 Td (Espa\\361a en una con-) Tj '
                        b'0 -10 Td (ferencia \\253larga\\273) Tj ET', b''])
        expected = b'Espana en una\nconferencia\n"larga"\n'
        self.assertEqual(self.call('--reflow', '--cols', 13), expected)
        self.assertEqual(self.call('--reflow', '--cols', 1).replace(b'\n', b''),
                         b'Espanaenunaconferencia"larga"')
        self.assertEqual(self.call('--reflow', '--page', 2), b'')
        self.call('--reflow', '--output', 'page.txt', '--cols', 13)
        self.assertEqual((self.root / 'page.txt').read_bytes(), expected)
        self.call('--reflow', '--ppm', 'page.ppm', error=True)

    def test_reading_navigation(self):
        pdf(self.path, [b'BT /F 5 Tf 10 150 Td (alpha beta gamma delta) Tj ET',
                        b'BT /F 5 Tf 10 150 Td (next) Tj ET'])
        args = ['--cols', 6, '--rows', 2]
        self.assertEqual(self.call(*args, '--reflow', '--interactive', keys=b'\nk\nj\n\nq\n'),
                         b'alpha\nbeta\ngamma\ndelta\nalpha\nbeta\ngamma\ndelta\nnext\n')
        self.assertEqual(self.call('--layout', '--interactive', keys=b't\nt\nq\n'),
                         self.call() + self.call('--reflow') + self.call())

    def test_mixed_default(self):
        pdf(self.path, [b'BT /F 4 Tf 20 175 Td (Read this full sentence) Tj ET '
                        b'80 80 80 40 re f '
                        b'BT /F 4 Tf 20 30 Td (Figure caption) Tj ET', demo])
        mixed = self.call('--mixed')
        self.assertIn(b'Read this full sentence', mixed)
        self.assertIn(b'Figure caption', mixed)
        self.assertLess(mixed.index(b'sentence'), mixed.index(b'@@@@'))
        self.assertLess(mixed.rindex(b'@@@@'), mixed.index(b'Figure'))
        self.assertEqual(self.call('--interactive', keys=b'q\n'), mixed)
        self.assertEqual(self.call('--interactive', keys=b'd\nt\nm\nq\n'),
                         mixed + self.call('--layout') + self.call('--reflow') + mixed)
        self.assertEqual(self.call('--mixed', '--page', 2, '--preset', 'potato'),
                         self.call('--layout', '--page', 2, '--preset', 'potato'))
        self.call('--mixed', '--ppm', 'page.ppm', error=True)

    def test_mixed_covered_text(self):
        pdf(self.path, [b'BT /F 5 Tf 10 160 Td (visible text) Tj ET '
                        b'BT /F 5 Tf 10 60 Td (covered text) Tj ET '
                        b'1 g 0 0 400 100 re f'])
        self.assertEqual(self.call('--mixed').strip(), b'visible text')

    def test_stencil(self):
        # Five bits and three padding bits per row. Top left paints, bottom left is clear.
        attrs = (b'/Subtype /Image /ImageMask true /Width 5 /Height 2 '
                 b'/BitsPerComponent 1 /Filter /FlateDecode ')
        for decode, expected in [(b'', b'@ '), (b'/Decode [1 0]', b' @')]:
            mask = stream(zlib.compress(bytes([0x78, 0x80])), attrs + decode)
            pdf(self.path, [DRAW, b'0 g 0 0 400 200 re f 1 g ' + DRAW], mask)
            for page in [1, 2]:
                lines = self.call('--page', page).splitlines()
                self.assertEqual(lines[0][:1] + lines[-1][:1], expected)
                expected = expected[::-1]

    def test_paint_order(self):
        text = b'BT /F 12 Tf 10 100 Td (X) Tj ET '
        white = b'q 1 g 0 0 400 200 re f Q '
        pdf(self.path, [white+text, text+white])
        self.assertIn(b'X', self.call())
        self.assertFalse(self.call('--page', 2).strip())

    def test_transform_clip_curve_and_fill(self):
        pdf(self.path, [b'q 1 0 0 1 200 0 cm 0 0 50 200 re W n 0 0 200 200 re f Q',
                        b'0 0 m 100 200 300 200 400 0 c S',
                        b'0 0 m 400 0 l 200 200 l h 190 90 20 20 re f*'])
        self.assertEqual(self.call().splitlines()[4], b' '*40 + b'@'*10 + b' '*30)
        self.assertIn(b'/', self.call('--page', 2))
        row = self.call('--page', 3).splitlines()[10]
        self.assertEqual(row[37:43], b'@    @')

    def test_rotation_pan_zoom(self):
        pdf(self.path, [demo], rotate=90)
        self.assertEqual(len(self.call().splitlines()), 40)
        self.assertEqual(len(self.call().splitlines()[0]), 40)
        pdf(self.path, [b'200 100 100 100 re f'])
        self.assertFalse(self.call('--zoom', 2).strip())
        self.assertEqual(self.call('--zoom', 2, '--x', 80).splitlines()[0], b'@'*40+b' '*40)

    def test_image(self):
        rgb = image(2, 1, b'\0\0\0\xff\xff\xff', True)
        pdf(self.path, [DRAW, DRAW.replace(b'400 0 0 200 0',b'-400 0 0 200 400')], rgb)
        row = b'@'*40+b' '*40
        self.assertEqual(self.call().splitlines()[0], row)
        self.assertEqual(self.call('--page', 2).splitlines()[0], row[::-1])
        pdf(self.path, [DRAW], image(800, 200, b'\0\xff'*80000))
        self.assertEqual(set(self.call().strip().replace(b'\n', b'')), {ord('+')})

    def test_stream_image_reuse(self):
        attrs = (b'/Subtype /Image /Width 2 /Height 1 /ColorSpace /DeviceRGB '
                 b'/BitsPerComponent 8 /Interpolate true /Decode [0 1 0 1 0 1]')
        data = b'\0\0\0\xff\xff\xff'
        draw = b'q 200 0 0 200 0 0 cm /Im Do Q q -200 0 0 200 400 0 cm /Im Do Q'
        for obj in [stream(data, attrs),
                    stream(zlib.compress(data), attrs + b' /Filter [/FlateDecode]')]:
            pdf(self.path, [draw, DRAW], obj)
            self.call(1000, 'repeat', 1, 2, 1)
            self.assertEqual(self.call(), (b'@'*20+b' '*40+b'@'*20+b'\n')*20)
            self.call('--ppm', 'alone.ppm')
            self.assertEqual((self.root/'alone.ppm').read_bytes(),
                             (self.root/'repeat_p1.ppm').read_bytes())

    def test_stream_image_extra_data(self):
        pdf(self.path, [DRAW], image(1, 1, b'\0\xff'))
        self.assertIn(b'invalid image length', self.call(1000, 'bad', 1, error=True))
        self.assertFalse((self.root/'bad_p1.ppm').exists())

    def test_predictor(self):
        pdf(self.path, [DRAW], image(2, 2, b'\x01\0\xff\x02\0\0', False,
            b'/DecodeParms << /Predictor 15 /Columns 2 /Colors 1 /BitsPerComponent 8 >>'))
        self.assertEqual(self.call().splitlines()[-1], b'@'*40+b' '*40)

    def test_invalid(self):
        for im in [image(100000,100000,b''), image(800,200,b'\0')]:
            pdf(self.path, [DRAW], im)
            self.call(error=True)
        for key, n in [('--cols',2**40), ('--zoom','nan'), ('--rows',0)]:
            self.call(key,n,error=True)

    def test_dash_phase_and_subcell(self):
        pdf(self.path, [b'[20 20] 0 d 0 95 m 400 95 l S',
                        b'[20 20] 20 d 0 95 m 400 95 l S',
                        b'[.001 .001] 0 d 10 w 0 95 m 400 95 l S'])
        self.assertEqual(self.call().splitlines()[10], b'----    '*10)
        self.assertEqual(self.call('--page',2).splitlines()[10], b'    ----'*10)
        self.assertEqual(self.call('--page',3).splitlines()[10], b'+'*80)

    def test_function_shade(self):
        fn = stream(b'{ pop }', b'/FunctionType 4 /Domain [0 1 0 1] /Range [0 1]')
        resources = (b'/Shading << /S << /ShadingType 1 /ColorSpace /DeviceGray '
                     b'/Matrix [400 0 0 200 0 0] /Function 4 0 R >> >>')
        pdf(self.path, [b'/S sh', b'-1 0 0 1 400 0 cm /S sh'], fn, resources=resources)
        row = self.call().splitlines()[10]
        self.assertTrue(row.startswith(b'@@') and row.endswith(b'  '))
        self.assertGreater(len(set(row)), 10)
        self.assertEqual(self.call('--page', 2).splitlines()[10], row[::-1])

    def test_gradient_and_triangle_clip(self):
        resources = (b'/Shading << /S << /ShadingType 2 /ColorSpace /DeviceGray '
                     b'/Coords [0 0 400 0] /Function << /FunctionType 2 /Domain [0 1] '
                     b'/C0 [0] /C1 [1] /N 1 >> >> >>')
        pdf(self.path, [b'/S sh',b'0 0 m 400 0 l 0 200 l h W n /S sh'], resources=resources)
        row = self.call().splitlines()[10]
        self.assertTrue(row.startswith(b'@@') and row.endswith(b'  '))
        self.assertGreater(len(set(row)), 6)
        self.assertFalse(self.call('--page',2).splitlines()[2][20:].strip())

    def form_page(self, ops, leaf=b'0 0 100 200 re f', child=6):
        group = b'/Group << /S /Transparency /I true /CS /DeviceRGB >>'
        box = b'/Subtype /Form /BBox [0 0 200 200] '
        write_objects(self.path, [
            b'<< /Type /Catalog /Pages 2 0 R >>',
            b'<< /Type /Pages /Count 1 /Kids [3 0 R] >>',
            b'<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 200] ' + group +
            b' /Resources << /XObject << /Block 5 0 R >> /ExtGState << /Fade << /ca .5 >> '
            b'/Half << /SMask << /S /Luminosity /G 8 0 R >> >> >> >> /Contents 4 0 R >>',
            stream(ops),
            stream(b'/Mark Do', box + group + b' /Resources << /XObject << /Mark %d 0 R >> >>' % child),
            stream(leaf, box + b'/Resources << /Font << /F 7 0 R >> >>'),
            b'<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>',
            stream(b'1 g 0 0 50 200 re f', box + b'/Group << /S /Transparency /CS /DeviceGray >>')])

    def test_form_instances(self):
        self.form_page(b'q /Half gs /Block Do Q q /Fade gs -1 0 0 1 400 0 cm /Block Do Q')
        self.assertEqual(self.call().splitlines()[10], b'@'*10+b' '*50+b'+'*20)
        self.assertEqual(self.call('--zoom', 2, '--x', 80).splitlines()[10], b' '*40+b'+'*40)

    def test_form_state_and_text(self):
        self.form_page(b'/Block Do 1 g 1 0 0 1 200 0 cm /Block Do')
        self.assertEqual(self.call().splitlines()[10], b'@'*20+b' '*60)
        self.form_page(b'/Block Do 1 0 0 1 200 0 cm /Block Do',
                       b'BT /F 8.33333 Tf 10 100 Td (ASCII) Tj ET')
        self.assertEqual(self.call().count(b'ASCII'), 2)

    def test_form_cycle(self):
        self.form_page(b'/Block Do', child=5)
        self.call(1000, 'cycle', 1, error=True)
        self.assertFalse((self.root/'cycle_p1.ppm').exists())

    def test_tiles(self):
        pattern = stream(b'0 0 20 40 re f', b'/Type /Pattern /PatternType 1 /PaintType 1 '
                         b'/TilingType 1 /BBox [0 0 40 40] /XStep 40 /YStep 40 /Resources << >>')
        pdf(self.path, [b'/Pattern cs /P scn 0 0 400 200 re f'],pattern,
            resources=b'/Pattern << /P 4 0 R >>')
        self.assertEqual(self.call().splitlines()[2],b'@@@@    '*10)

    def test_blend_and_mask(self):
        mask = stream(b'1 g 0 0 200 200 re f', b'/Type /XObject /Subtype /Form /BBox [0 0 400 200] '
                      b'/Group << /S /Transparency /CS /DeviceGray >> /Resources << >>')
        pdf(self.path,[b'/M gs 0 0 400 200 re f', b'0 0 400 200 re f /D gs 1 g 0 0 200 200 re f'],
            mask,resources=b'/ExtGState << /M << /SMask << /S /Luminosity /G 4 0 R >> >> '
                           b'/D << /BM /Difference >> >>')
        self.assertEqual(self.call().splitlines()[10],b'@'*40+b' '*40)
        self.assertEqual(self.call('--page',2).splitlines()[10],b' '*40+b'@'*40)

    def test_tiny_pattern_matrix(self):
        # Same footprint as test_tiles, expressed in much smaller units.
        pattern = stream(b'0 0 200000 400000 re f',
            b'/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 '
            b'/BBox [0 0 400000 400000] /XStep 400000 /YStep 400000 '
            b'/Matrix [.0001 0 0 .0001 0 0] /Resources << >>')
        pdf(self.path,[b'/Pattern cs /P scn 0 0 400 200 re f'],pattern,
            resources=b'/Pattern << /P 4 0 R >>')
        self.assertEqual(self.call().splitlines()[2], b'@@@@    '*10)

    def test_microscopic_labels(self):
        pdf(self.path, [b'BT /F .5 Tf 10 100 Td (ABCDEFG) Tj ET',
                        b'BT /F .5 Tf 10 100 Td (Z) Tj ET'])
        self.assertNotIn(b'?', self.call())
        self.assertIn(b'Z', self.call('--page',2))
        self.assertIn(b'ABCDEFG', self.call('--zoom',16.666667,'--x',32,'--y',155))

    def test_subcell_fill(self):
        # A strip lying between y=.25 and y=.75 in character space.
        pdf(self.path,[b'0 94 400 2 re f', b'0 94 400 2 re f 0 94 400 2 re f'])
        row = self.call().splitlines()[10]
        self.assertTrue(row.strip())
        self.assertNotEqual(row, self.call('--page',2).splitlines()[10])

    def test_cached_tile_clips(self):
        pattern = stream(b'0 0 20 40 re f', b'/Type /Pattern /PatternType 1 /PaintType 1 '
                         b'/TilingType 1 /BBox [0 0 40 40] /XStep 40 /YStep 40 /Resources << >>')
        pdf(self.path,[b'/Pattern cs /P scn 0 0 120 200 re f 240 0 160 200 re f'],
            pattern, resources=b'/Pattern << /P 4 0 R >>')
        self.assertEqual(self.call().splitlines()[8], b'@@@@    '*3+b' '*24+b'@@@@    '*4)

    def test_viewport_and_density(self):
        pdf(self.path, [b'1000 1000 m 1000 2000 2000 1000 2000 2000 c S',
            b'0 0 m 400 200 l S',
            b' '.join(b'%.5f g %d 0 20 200 re f' % (i/19,i*20) for i in range(20))])
        self.assertFalse(self.call().strip())
        self.assertIn(b'/',self.call('--page',2))
        self.assertGreaterEqual(len(set(self.call('--page',3).splitlines()[4])), 15)

    def test_bad_checksum_and_clip(self):
        obj = image(2, 1, b'\0\0')
        pdf(self.path, [b'0 0 200 200 re W n '+DRAW], obj)
        self.assertEqual(self.call().splitlines()[0], b'@'*40+b' '*40)
        data = zlib.compress(b'\0\0')
        pdf(self.path, [DRAW], obj.replace(data,data[:-1]+bytes([data[-1]^1])))
        events = list(map(json.loads,self.call(1000,'bad',1,error=True).splitlines()))
        self.assertIn('error',events[-1])
        self.assertFalse((self.root/'bad_p1.ppm').exists())

    def colors(self, *args):
        p = subprocess.run([BIN, self.path, '--color', *map(str, args)], cwd=self.root,
                           capture_output=True, timeout=10, check=True)
        palette = args[args.index('--palette')+1] if '--palette' in args else 'ansi256'
        def xterm(index):
            self.assertIn(index, range(16, 256))
            if index >= 232:
                return bytes([8 + (index-232)*10])*3
            cube = [0,95,135,175,215,255]
            return bytes(cube[(index-16)//step % 6] for step in (36,6,1))
        vga = bytes.fromhex('000000 aa0000 00aa00 aa5500 0000aa aa00aa 00aaaa aaaaaa '
                            '555555 ff5555 55ff55 ffff55 5555ff ff55ff 55ffff ffffff')
        rows = []
        code = re.compile(rb'\x1b\[([0-9;]+)m([ -~]+)')
        for line in p.stdout.splitlines():
            self.assertTrue(line.endswith(b'\x1b[0m'))
            row = []
            end = 0
            for match in code.finditer(line):
                self.assertEqual(match.start(), end)
                end = match.end()
                values = list(map(int,match[1].split(b';')))
                if palette == 'ansi256':
                    self.assertEqual(values[:2]+values[3:5], [38,5,48,5])
                    self.assertEqual(len(values),6)
                    fg,bg = xterm(values[2]),xterm(values[5])
                elif palette == 'ansi16':
                    a,b = values
                    a = a-30 if 30<=a<=37 else a-90+8
                    b = b-40 if 40<=b<=47 else b-100+8
                    self.assertTrue(0<=a<16 and 0<=b<16)
                    fg,bg = vga[3*a:3*a+3],vga[3*b:3*b+3]
                else:
                    self.assertEqual(values[:2]+values[5:7], [38,2,48,2])
                    fg,bg = bytes(values[2:5]),bytes(values[7:])
                row.extend((ch, fg, bg) for ch in match[2])
            self.assertEqual(line[end:], b'\x1b[0m')
            rows.append(row)
        self.assertTrue(rows)
        return rows

    def test_rgb(self):
        pdf(self.path, [b'1 0 0 rg 0 0 200 200 re f 0 0 1 rg 200 0 200 200 re f',
                        DRAW, b'0 0 1 rg 0 0 400 200 re f 1 1 0 rg BT /F 12 Tf 20 100 Td (Hi) Tj ET'],
            image(2, 1, bytes([255,0,0,0,0,255]), True))
        first = self.colors()
        self.assertEqual(self.colors('--page', 2), first)
        _, fg, bg = first[0][0]
        self.assertGreater(fg[0], fg[2])
        self.assertGreater(bg[0], bg[2])
        self.assertNotEqual(fg, bg)
        self.assertEqual(first[0][-1][2], bg[::-1])
        self.assertIn((ord('H'), b'\xff\xff\0', b'\0\0\xff'),
                      [c for row in self.colors('--page', 3) for c in row])
        self.call('--color', '--output', 'plain.txt')
        self.assertEqual((self.root/'plain.txt').read_bytes(), self.call('--mono'))
        self.call('--mono', '--ppm', 'mono.ppm')
        self.assertEqual(set((self.root/'mono.ppm').read_bytes().split(b'\n', 3)[3]), {0, 255})

    def test_color_toggle(self):
        pdf(self.path,[b'0 .7 .8 rg 0 0 400 200 re f'])
        mono = self.call('--mono')
        args = [BIN, self.path, '--interactive', '--layout', '--mono']
        output = subprocess.run(args, input=b'c\nc\nq\n', capture_output=True, check=True,
                                timeout=10).stdout
        self.assertIn(b'\x1b[38;5;', output)
        self.assertTrue(output.startswith(mono) and output.endswith(mono))
        self.assertEqual(re.sub(rb'\x1b\[[0-9;]+m', b'', output), mono * 3)

    def test_palettes(self):
        pdf(self.path,[b'.3 .5 .7 rg 0 0 200 200 re f 1 .8 0 rg 200 0 200 200 re f'])
        self.assertEqual(self.colors(), self.colors('--palette','ansi256'))
        self.assertNotEqual(self.colors(), self.colors('--palette','truecolor'))
        self.call('--palette','unknown',error=True)
        self.assertEqual(self.call('--palette','mono'), self.call('--mono'))
        plain = self.call()
        for name in ('ansi16','ansi256','truecolor'):
            self.assertEqual(self.call('--palette',name), plain)
            self.call('--palette',name,'--color','--output','plain.txt')
            self.assertEqual((self.root/'plain.txt').read_bytes(),plain)
            rows = self.colors('--palette',name)
            self.assertTrue(all(fg!=bg for row in rows for c,fg,bg in row if c!=32))
            self.call('--palette',name,'--ppm','check.ppm')
            data = (self.root/'check.ppm').read_bytes().split(b'\n',3)[3]
            colors = {a for row in rows for c,fg,bg in row for a in (fg,bg)}
            self.assertEqual({data[i:i+3] for i in range(0,len(data),3)}, colors)
        p = subprocess.run([BIN,self.path,'--interactive','--layout','--color'],cwd=self.root,
                           input=b'a\na\na\nq\n',capture_output=True,timeout=10,check=True)
        self.assertIn(b'\x1b[38;5;',p.stdout)
        self.assertIn(b'\x1b[38;2;',p.stdout)
        self.assertRegex(p.stdout,rb'\x1b\[(?:3|9)\d;(?:4|10)\dm')
        self.assertEqual(re.sub(rb'\x1b\[[0-9;]+m', b'', p.stdout),plain*4)

    def test_overlapping_mesh(self):
        def triangle(rgb):
            return b''.join(bytes([0, x, y]) + rgb for x,y in [(0,0),(255,0),(0,255)])
        red, blue = triangle(b'\xff\0\0'), triangle(b'\0\0\xff')
        attrs = (b'/ShadingType 4 /ColorSpace /DeviceRGB /BitsPerCoordinate 8 '
                 b'/BitsPerComponent 8 /BitsPerFlag 8 /Decode [0 400 0 200 0 1 0 1 0 1]')
        def paint(order):
            pdf(self.path,[b'/S sh'],stream(order,attrs),resources=b'/Shading << /S 4 0 R >>')
            return self.colors()
        self.assertEqual(paint(red+blue), paint(blue))
        self.assertEqual(paint(blue+red), paint(red))
        self.assertNotEqual(paint(red), paint(blue))

    def test_protocol_and_ppm(self):
        pdf(self.path, [demo + b" 1 0 0 rg 210 60 40 30 re f", b''])
        self.call('--output','a.txt','--ppm','a.ppm')
        text = (self.root/'a.txt').read_bytes()
        self.assertEqual(text,self.call())
        events = list(map(json.loads,self.call(1000,'arena',1,2).splitlines()))
        self.assertEqual([x['paso'] for x in events], ['motor','abrir','pagina','pagina'])
        self.assertEqual(events[2]['px'],[1000,500])
        self.assertEqual((self.root/'a.ppm').read_bytes(),(self.root/'arena_p1.ppm').read_bytes())
        self.call(640,'small',1)
        header = b'P6\n640 320\n255\n'
        data = (self.root/'small_p1.ppm').read_bytes()
        self.assertTrue(data.startswith(header))
        glyphs = [bytes(int(v,16) for v in re.findall(r'0x(..)',line))
                  for line in (HERE.parent/'font.h').read_text().splitlines() if '{ 0x' in line]
        self.assertTrue(all(any(g) for g in glyphs[33:127]))
        expected = bytearray()
        rows = self.colors('--layout')
        self.assertEqual(text,b''.join(bytes(c[0] for c in row)+b'\n' for row in rows))
        for row in rows:
            for y in range(16):
                for ch, fg, bg in row:
                    bits = glyphs[ch][y//2]
                    for x in range(8):
                        expected.extend(fg if bits & (1<<x) else bg)
        self.assertEqual(data[len(header):],bytes(expected))


if __name__ == '__main__':
    unittest.main(verbosity=2)
