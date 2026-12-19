"""Run Arena's generator with disk-backed ObjStm buckets and packed xref entries.
Only for generating test inputs. Not imported by the reader or the benchmark.
"""
from pathlib import Path
import struct
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[4]))
import generar


class Bucket:
    def __init__(self):
        self.file = tempfile.TemporaryFile()
        self.n = 0

    def append(self, item):
        num, body = item
        self.file.write(struct.pack('II', num, len(body)))
        self.file.write(body)
        self.n += 1

    def __iter__(self):
        self.file.seek(0)
        for _ in range(self.n):
            num, size = struct.unpack('II', self.file.read(8))
            yield num, self.file.read(size)

    def __len__(self):
        return self.n

    def clear(self):
        self.file.seek(0)
        self.file.truncate()
        self.n = 0


class Offsets:
    def __init__(self):
        from array import array
        self.entries = array('q')

    def __len__(self):
        return len(self.entries)

    def extend(self, zeros):
        self.entries.extend(zeros)

    def __setitem__(self, i, value):
        if isinstance(value, tuple):
            stream, index = value
            if not 0 <= index < 65536:
                raise ValueError('object stream index too large')
            value = -(stream * 65536 + index)
        self.entries[i] = value

    def __getitem__(self, i):
        v = self.entries[i]
        return divmod(-v, 65536) if v < -1 else v


class CompactPDF(generar.PDF):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        if self.objstm:
            self.buckets = [Bucket() for _ in self.buckets]
            self.off = Offsets()


if __name__ == '__main__':
    generar.PDF = CompactPDF
    generar.main()
