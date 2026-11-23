#!/usr/bin/env python3
"""cauber.py PACKDIR LOG [LOG ...]: add CoreAnimation's uber shader variants
to a pipeline pack built by capack.py (docs/gpu-plan.md G5 R3c-6).

CA builds some descriptor pipelines from its uber shaders (fixed_vert_lph_spc,
fixed_frag_lph_cph in QuartzCore's default.metallib) specialized with
MTLFunctionConstantValues at run time. pipelinelib has no precompiled variant
for them, so MarbleMetal logs, for every pipeline it cannot find, the
constants of both functions:

  UBER <label> V|F <offset> name=v[,v..] name=v ..   (100-character chunks)

Chunks from all LOGs are put back together (the USB log drops bytes: a chunk
must be 100 characters unless it is the last). For each label with both
stages complete, air2ir3 (marble-mesa container) translates the uber AIR with
AIR2NIR_FC naming the constants; the result joins PACKDIR as pipeline
<label key>. Run it again after every capack.py run (capack rewrites
pipelines.json).
"""
import json
import os
import re
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(__file__))
import capack  # noqa: E402
from pipelinelib import PipelineLib  # noqa: E402

UBER = re.compile(r"UBER com\.apple\.coreanimation\.draw\.(\S+) ([VF]) (\d+) (.*)$")
MISS = re.compile(r"NOT IN PACK: label com\.apple\.coreanimation\.draw\.(\S+), vertex (\S+), fragment (\S+),")
CHUNK = 100  # whole UBER lines stay under the USB log's ~256-byte pieces


def read_logs(paths):
    chunks, funcs = {}, {}
    for p in paths:
        for line in open(p, 'rb').read().decode('latin-1').splitlines():
            # usblog.py tags each ~256-byte piece of a process's stderr with "|proc| "
            line = line[:1] + re.sub(r"\|[\w.-]+\| ?", "", line[1:])
            # lines whose newline got lost arrive glued together: one UBER each
            for piece in re.split(r"(?=UBER com\.apple)", line):
                piece = re.sub(r"MMTL \d+ [\w.-]+: $", "", piece)
                if m := UBER.match(piece):
                    chunks.setdefault((m[1], m[2]), {}).setdefault(int(m[3]), set()).add(m[4])
            if m := MISS.search(line):
                funcs[m[1]] = (m[2], m[3])
    return chunks, funcs


def assemble(parts):
    """the constants string, or None when a chunk is missing or damaged"""
    # older logs used 160-character chunks: the step is the first offset
    step = min([o for o in parts if o > 0] or [CHUNK])
    out, off = '', 0
    while off in parts:
        full = [c for c in parts[off] if len(c) == step]
        if full:
            out += full[0]
            off += step
            continue
        # a short chunk is the last one only if nothing follows it
        last = [c for c in parts[off] if c.endswith(' ')]
        return out + last[0] if last and off + step not in parts else None
    return out if out.endswith(' ') else None


ITEM = re.compile(r"fc_\w+=-?\d+(,-?\d+)*$")


def valid(text):
    return text is not None and all(ITEM.match(t) for t in text.split())


def constants(text):
    fc = {}
    for item in text.split():
        name, _, v = item.partition('=')
        fc[name] = [int(x) for x in v.split(',') if x]
    return fc


def main():
    out = os.path.abspath(sys.argv[1])
    chunks, funcs = read_logs(sys.argv[2:])
    pack = json.load(open(out + '/pipelines.json'))
    npair = 1 + max(e['pair'] for e in pack.values())
    lib = PipelineLib(capack.LIB)
    added = 0
    for key in sorted({k for k, _ in chunks}):
        v, f = (assemble(chunks.get((key, s), {})) for s in 'VF')
        if not valid(v) or not valid(f) or key not in funcs:
            print('%s: constants incomplete in the logs, skipped' % key, file=sys.stderr)
            continue
        fc = constants(v)
        fc.update(constants(f))
        w = '%s/u_%s' % (capack.WORK, key)
        os.makedirs(w, exist_ok=True)
        with open(w + '/constants.fc', 'w') as fh:
            for name, vals in sorted(fc.items()):
                fh.write('%s %s\n' % (name, ' '.join(map(str, vals))))
        for fn, tag in zip(funcs[key], ('vert', 'frag')):
            open('%s/%s.bc' % (w, tag), 'wb').write(lib.function_air(fn))
        r = subprocess.run(['docker', 'exec', '-e', 'AIR2NIR_FC=' + capack.cpath(w + '/constants.fc'), 'marble-mesa',
                            '/root/mb/src/freedreno/air2ir3/air2ir3', capack.cpath(w), capack.cpath(w + '/vert.bc'),
                            capack.cpath(w + '/frag.bc')], capture_output=True, text=True)
        if r.returncode:
            print('%s: air2ir3 failed, skipped: %s' % (key, r.stderr.strip()[-400:]), file=sys.stderr)
            continue
        n = npair
        npair += 1
        for x in ('vs.nir', 'fs.nir', 'vs.const', 'fs.const'):
            if os.path.exists('%s/%s' % (w, x)):
                shutil.copy('%s/%s' % (w, x), '%s/p%d.%s' % (out, n, x))
        bind = json.load(open(w + '/bind.json'))
        # vertex and colour state come from CA's descriptor at run time
        pack[key] = {'pair': n, 'functions': list(funcs[key]), 'key': key, 'warm': False, 'vs': bind['vs'],
                     'fs': bind['fs'], 'varyings': bind['varyings'], 'attributes': [], 'layouts': [], 'colors': [],
                     'constants': fc}
        print('%s: pair %d' % (key, n), file=sys.stderr)
        added += 1
    json.dump(pack, open(out + '/pipelines.json', 'w'), indent=1, sort_keys=True)
    print('%s: %d uber variants added, %d pipelines' % (out, added, len(pack)), file=sys.stderr)


if __name__ == '__main__':
    main()
