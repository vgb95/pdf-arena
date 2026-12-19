"""Small deterministic PDF fixtures, using only the standard library."""
from pathlib import Path


def stream(data, attrs=b''):
    return (b'<< ' + attrs + b' /Length %d >>\nstream\n' % len(data)
            + data + b'\nendstream')


def pdf(path, pages, image=None, rotate=0, resources=b''):
    objs = [b'<< /Type /Catalog /Pages 2 0 R >>',
            b'<< /Type /Pages /Count %d /Kids [' % len(pages)
            + b''.join(b'%d 0 R ' % (5+2*i) for i in range(len(pages))) + b'] >>',
            b'<< /Type /Font /Subtype /Type1 /BaseFont /Courier /Encoding /WinAnsiEncoding >>',
            image or b'null']
    for data in pages:
        objs.extend([b'<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 200] '
                     b'/Rotate %d /Contents %d 0 R ' % (rotate, len(objs)+2)
                     + b'/Resources << /Font << /F 3 0 R >> /XObject << /Im 4 0 R >> '
                     + resources + b' >> >>',
                     stream(data)])
    write_objects(path, objs)


def write_objects(path, objs):
    buf = bytearray(b'%PDF-1.6\n')
    offsets = []
    for i, obj in enumerate(objs, 1):
        offsets.append(len(buf))
        buf.extend(b'%d 0 obj\n' % i + obj + b'\nendobj\n')
    start = len(buf)
    buf.extend(b'xref\n0 %d\n0000000000 65535 f \n' % (len(objs)+1))
    for offset in offsets:
        buf.extend(b'%010d 00000 n \n' % offset)
    buf.extend(b'trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n'
               % (len(objs)+1, start))
    Path(path).write_bytes(buf)


demo = (b'2 w 15 10 370 180 re S BT /F 16.6667 Tf 40 145 Td (ASSCII PDF Engine) Tj ET '
        b'45 30 55 35 re f 120 30 55 60 re f 195 30 55 80 re f '
        b'275 30 m 315 110 l 355 30 l S')


if __name__ == '__main__':
    pdf('demo.pdf', [demo, b''])
