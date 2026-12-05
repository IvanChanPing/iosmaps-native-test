"""Purpose: compile native scene keys 80/81/82 without a handwritten zoom table.

Invocation: python3 generate_scene_lighting.py DECODER_DIR SCENE_STYL OUTPUT.
Contract: reuse stylfile/stylbits; scene applyStyle uses inherited/base sets then
only active half-open zoom intervals, followed by matching client conditionals.
Selectors are ordinary day/emphasis/GroundMode (1=0,69=1,81=1). Output ISL1
contains source SHA256 and 24 rows of normalized shadow/radius/intensity floats.
Verification: SceneLightingHostTest checks real-scene boundaries and sampling.
"""
import hashlib
import struct
import sys
from pathlib import Path


def main(decoder_dir, scene_path, output_path):
    sys.path.insert(0, decoder_dir)
    from stylfile import decode_header, decode_property_sets, decode_styles
    from stylbits import Bits, chapters

    source = Path(scene_path).read_bytes()
    chunks = chapters(scene_path)
    header = decode_header(chunks[1])
    properties = decode_property_sets(chunks[20], header)
    decoded = decode_styles(chunks[21], header, properties['psiBits'])
    styles = decoded['styles']
    selected = [i for i, style in enumerate(styles) if style['name'] == 'Lighting-Base']
    if len(selected) != 1:
        raise ValueError('Scene must identify exactly one Lighting-Base')
    clients = {65536: 0, 65537: 0, 65605: 1, 65617: 1}

    def values(index):
        result = {}
        for key in (80, 81, 82):
            raw = properties['sets'][index].get(key)
            if raw is None:
                continue
            start, width, kind = raw
            if (width, kind) != (8, 1):
                raise ValueError('Unexpected scene normalized scalar encoding')
            bits = Bits(chunks[20])
            bits.pos = start
            result[key] = bits.uint(8) / 255.0
        return result

    def apply_block(block, zoom, result):
        result.update(values(block['psi']))
        for low, high, index in block['zooms']:
            if low / 8.0 - 0.001 <= zoom < high / 8.0:
                result.update(values(index))

    def apply(index, zoom, visiting):
        if index in visiting:
            raise ValueError('Scene inheritance cycle')
        style = styles[index]
        result = {}
        for parent in style['inherits']:
            result.update(apply(parent, zoom, visiting | {index}))
        apply_block(style, zoom, result)
        for condition in style['conditional']:
            if all(clients.get(key) in allowed for key, allowed in condition['conditions']):
                apply_block(condition, zoom, result)
        return result

    output = bytearray(b'ISL1') + hashlib.sha256(source).digest()
    for zoom in range(24):
        row = apply(selected[0], zoom, set())
        if set(row) != {80, 81, 82}:
            raise ValueError('Selected scene lacks an explicit lighting property')
        output += struct.pack('<3f', *(row[key] for key in (80, 81, 82)))
    Path(output_path).write_bytes(output)
    if Path(output_path).read_bytes() != output:
        raise IOError('Scene asset readback differs')
    print('ISL1', len(output), 'bytes; styles', len(styles), 'sets', len(properties['sets']),
          'source SHA256', hashlib.sha256(source).hexdigest())


if __name__ == '__main__':
    if len(sys.argv) != 4:
        raise SystemExit('usage: generate_scene_lighting.py DECODER_DIR SCENE_STYL OUTPUT')
    main(*sys.argv[1:])
