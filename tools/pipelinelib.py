#!/usr/bin/env python3
"""Read a Metal pipeline library directory (QuartzCore default.pipelinelib).

Layout (iOS 16.7, measured on QuartzCore):
  functions        "LPPM" header; u64 count at 0x28; 48-byte entries at 0x30
                   (32-byte hash, u64 offset, u64 size); offsets are relative
                   to the end of the table. Each entry is a single-function
                   metallib (MTLB) holding AIR bitcode.
  pipelines.desc   u32 section count (11) then section offsets. Section 1:
                   function names -> function index; section 3: pipeline
                   names -> pipeline index; section 7: pipeline records
                   ("com.apple.coreanimation.draw.<name>" followed by the
                   vertex and fragment function names).
  pipelines.gNNp   AGX binaries per GPU generation (unused here).

Function name index i is the i-th function in file order (the table itself
is sorted by hash). Pipeline records may also name functions of the
framework's default.metallib (e.g. downsample_4_frag_lph); those are taken
from ../default.metallib.

  pipelinelib.py DIR list                      pipeline -> vert, frag
  pipelinelib.py DIR extract OUT NAME...       write OUT/<fn>.bc for each
                                               pipeline's functions
  pipelinelib.py DIR functions                 function index, name, source
"""
import re
import struct
import sys

REC = re.compile(rb'\x02\x00\x00\x00(\x0c|\x10)\x00\x00\x00(\x10|\x0c)\x00\x00\x00(....)([\x20-\x7e]+)\x00', re.S)


class PipelineLib:
    def __init__(self, path):
        self.path = path
        self.desc = open(path + '/pipelines.desc', 'rb').read()
        self.fns = open(path + '/functions', 'rb').read()
        d = self.desc
        nsec = struct.unpack_from('<I', d, 0)[0]
        self.sec = struct.unpack_from('<%dI' % nsec, d, 4)
        self.fn_index = self._names(self.sec[1], self.sec[2])
        self.pl_index = self._names(self.sec[3], self.sec[4])
        n = struct.unpack_from('<Q', self.fns, 0x28)[0]
        base = 0x30 + 48 * n
        self.entries = []
        for i in range(n):
            e = 0x30 + 48 * i
            off, size = struct.unpack_from('<QQ', self.fns, e + 32)
            self.entries.append((self.fns[e:e + 32], base + off, size))
        # function name index i is the i-th function in file order
        self.entries.sort(key=lambda t: t[1])
        self.metal = None
        self.pipelines = self._pipelines()

    def _names(self, s, e):
        out = {}
        for m in REC.finditer(self.desc[s:e]):
            out[m.group(4).decode()] = struct.unpack('<I', m.group(3))[0]
        return out

    def _pipelines(self):
        d = self.desc
        out = {}
        pre = b'com.apple.coreanimation.draw.'
        for m in re.finditer(re.escape(pre) + rb'([\x20-\x7e]+)\x00', d):
            name = m.group(1).decode()
            fns = []
            for r in REC.finditer(d, m.end(), m.end() + 0x200):
                if r.group(1) != b'\x10':
                    break
                fns.append((r.group(4).decode(), struct.unpack('<I', r.group(3))[0]))
                if len(fns) == 2:
                    break
            out[name] = fns
        return out

    def metallib(self, idx):
        _, off, size = self.entries[idx]
        return self.fns[off:off + size]

    def air(self, idx):
        lib = self.metallib(idx)
        w = lib.find(b'\xde\xc0\x17\x0b')
        _, _, off, size, _ = struct.unpack_from('<5I', lib, w)
        return lib[w + off:w + off + size]

    def source_name(self, idx):
        lib = self.metallib(idx)
        j = lib.find(b'NAME')
        n = struct.unpack_from('<H', lib, j + 4)[0]
        return lib[j + 6:j + 6 + n - 1].decode()

    def function_air(self, name):
        """name as written in a pipeline record -> AIR bitcode or None."""
        if name in self.fn_index:
            return self.air(self.fn_index[name])
        if self.metal is None:
            self.metal = metallib_functions(open(self.path + '/../default.metallib', 'rb').read())
        return self.metal.get(name)


def metallib_functions(lib):
    """MTLB file -> {function name: AIR bitcode}."""
    fl_off = struct.unpack_from('<Q', lib, 0x18)[0]
    bc_off = struct.unpack_from('<Q', lib, 0x48)[0]
    count = struct.unpack_from('<I', lib, fl_off)[0]
    p = fl_off + 4
    out = {}
    for _ in range(count):
        size = struct.unpack_from('<I', lib, p)[0]
        q, end = p + 4, p + size
        name = boff = None
        while q < end:
            tag = lib[q:q + 4]
            if tag == b'ENDT':
                break
            n = struct.unpack_from('<H', lib, q + 4)[0]
            v = lib[q + 6:q + 6 + n]
            if tag == b'NAME':
                name = v[:-1].decode()
            elif tag == b'OFFT':
                boff = struct.unpack_from('<Q', v, 16)[0]
            q += 6 + n
        p = end
        w = bc_off + boff
        _, _, o, sz, _ = struct.unpack_from('<5I', lib, w)
        out[name] = lib[w + o:w + o + sz]
    return out


def main():
    lib = PipelineLib(sys.argv[1])
    cmd = sys.argv[2]
    if cmd == 'list':
        for n, fns in sorted(lib.pipelines.items()):
            print(n, ' '.join(f for f, _ in fns))
    elif cmd == 'functions':
        inv = {v: k for k, v in lib.fn_index.items()}
        for i in range(len(lib.entries)):
            print(i, inv.get(i), lib.source_name(i))
    elif cmd == 'extract':
        out = sys.argv[3]
        for pl in sys.argv[4:]:
            for fn, _ in lib.pipelines[pl]:
                bc = lib.function_air(fn)
                if bc is None:
                    print('missing', pl, fn, file=sys.stderr)
                    continue
                open('%s/%s.bc' % (out, fn), 'wb').write(bc)
            print(pl, ' '.join(f for f, _ in lib.pipelines[pl]))
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main()
