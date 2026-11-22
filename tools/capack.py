#!/usr/bin/env python3
"""Build the CoreAnimation pipeline pack MarbleMetal loads (G5 R3b).

  capack.py OUTDIR [PIPELINE ...]     (default: build-local/g4/ca21.txt)

For every pipeline: its vertex/fragment AIR (tools/pipelinelib.py) goes
through air2ir3 in the marble-mesa container, which writes the translated
NIR serialized (what the device compiles with ir3) and what each stage
binds. OUTDIR gets p<N>.vs.nir, p<N>.fs.nir, p<N>.{vs,fs}.const (module
constant data, when present) per unique shader pair and pipelines.json:

  {"<name>": {"pair": N, "functions": [vertex, fragment], "vs": {bindings}, "fs": {bindings},
              "varyings": [...], "attributes": [{index, format, offset,
              buffer}], "layouts": [{buffer, stride}], "colors": [{index,
              format, blending, src_rgb, dst_rgb, rgb_op, src_alpha,
              dst_alpha, alpha_op, write_mask}]}}
  (layouts: {buffer slot, step_function, stride})

Formats are MTLPixelFormat / MTLVertexFormat numbers as in the record.
"""
import json
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(__file__))
from pipelinelib import PipelineLib, pipeline_state  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..'))
LIB = ROOT + '/build-local/ipsw/mnt-os/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib'
WORK = ROOT + '/build-local/g4/capack-work'
COLOR_KEYS = ['index', 'format', 'blending', 'src_rgb', 'dst_rgb', 'rgb_op', 'src_alpha', 'dst_alpha',
              'alpha_op', 'write_mask']
COLOR_DEFAULT = {'blending': 0, 'src_rgb': 1, 'dst_rgb': 0, 'rgb_op': 0, 'src_alpha': 1, 'dst_alpha': 0,
                 'alpha_op': 0, 'write_mask': 15}


def cpath(p):
    return p.replace(ROOT, '/w')


def main():
    out = os.path.abspath(sys.argv[1])
    names = sys.argv[2:] or open(ROOT + '/build-local/g4/ca21.txt').read().split()
    lib = PipelineLib(LIB)
    os.makedirs(out, exist_ok=True)
    os.makedirs(WORK, exist_ok=True)
    pairs, pack = {}, {}
    for name in names:
        vf = [f for f, _ in lib.pipelines[name]]
        key = tuple(vf)
        if key not in pairs:
            n = len(pairs)
            pairs[key] = n
            w = '%s/p%d' % (WORK, n)
            os.makedirs(w, exist_ok=True)
            for f, tag in zip(vf, ('vert', 'frag')):
                open('%s/%s.bc' % (w, tag), 'wb').write(lib.function_air(f))
            r = subprocess.run(['docker', 'exec', 'marble-mesa', '/root/mb/src/freedreno/air2ir3/air2ir3',
                                cpath(w), cpath(w + '/vert.bc'), cpath(w + '/frag.bc')],
                               capture_output=True, text=True)
            if r.returncode:
                sys.exit('%s: air2ir3 failed: %s' % (name, r.stderr[-400:]))
            for f in ('vs.nir', 'fs.nir', 'vs.const', 'fs.const'):
                if os.path.exists('%s/%s' % (w, f)):
                    shutil.copy('%s/%s' % (w, f), '%s/p%d.%s' % (out, n, f))
            print('pair %d: %s + %s' % (n, vf[0], vf[1]), file=sys.stderr)
        n = pairs[key]
        bind = json.load(open('%s/p%d/bind.json' % (WORK, n)))
        st = pipeline_state(lib, name)
        colors = []
        for c in st['colors']:
            e = dict(COLOR_DEFAULT)
            e.update({COLOR_KEYS[k]: v for k, v in c.items() if k < len(COLOR_KEYS)})
            colors.append(e)
        pack[name] = {
            'pair': n, 'functions': vf, 'vs': bind['vs'], 'fs': bind['fs'], 'varyings': bind['varyings'],
            'attributes': [{'index': a.get(0, 0), 'format': a.get(1, 0), 'offset': a.get(2, 0),
                            'buffer': a.get(3, 0)} for a in st['attributes']],
            # layout items are indexed by buffer slot; key 0 is the step function (1 per vertex)
            'layouts': [{'buffer': i, 'step_function': l.get(0, 1), 'stride': l.get(3, 0)}
                        for i, l in enumerate(st['layouts'])],
            'colors': colors,
        }
    json.dump(pack, open(out + '/pipelines.json', 'w'), indent=1, sort_keys=True)
    print('%s: %d pipelines, %d shader pairs' % (out, len(pack), len(pairs)), file=sys.stderr)


if __name__ == '__main__':
    main()
