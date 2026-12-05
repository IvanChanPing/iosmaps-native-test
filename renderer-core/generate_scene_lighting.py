"""Purpose: compile native scene keys 80/81/82 without a handwritten zoom table.

Invocation: python3 generate_scene_lighting.py DECODER_DIR SCENE_STYL OUTPUT [DAY_STYL].
Contract: reuse stylfile/stylbits; scene applyStyle uses inherited/base sets then
only active half-open zoom intervals, followed by matching client conditionals.
Selectors are ordinary day/emphasis/GroundMode (1=0,69=1,81=1). Output ISL1
contains source SHA256 and 24 rows of normalized shadow/radius/intensity floats;
ISL2 also carries the day digest and 24 SSAO/tint/sky rows.
Verification: SceneLightingHostTest checks real-scene boundaries and sampling.
"""
import hashlib
import struct
import sys
from pathlib import Path


def main(decoder_dir, scene_path, output_path, day_path=None):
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

    keys = {80: 80, 81: 81, 82: 82}
    def values(index):
        result = {}
        for encoded, key in keys.items():
            raw = properties['sets'][index].get(encoded)
            if raw is None:
                continue
            start, width, kind = raw
            bits = Bits(chunks[20])
            bits.pos = start
            if kind != 1:
                raise ValueError('Unexpected lighting property kind')
            if key in (92, 238, 459):
                if width != 32: raise ValueError('Unexpected RGBA width')
                rgba = bits.uint(32)
                result[key] = tuple(((rgba >> shift) & 255) / 255.0 for shift in (24, 16, 8))
            elif key == 456:
                if width != 32: raise ValueError('Unexpected intensity width')
                result[key] = struct.unpack('<f', struct.pack('<I', bits.uint(32)))[0]
            else:
                if width != 8: raise ValueError('Unexpected normalized scalar width')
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
    # Purpose: extend the same inherited/conditional STYL resolver for daytime SSAO
    # and sky. Invocation: optional DAY_STYL argument. Contract: ISL2 appends a day
    # digest and 24 twelve-float rows; missing radius retains native fallback 1.
    # Encoded PropertyID indices are the native registration table, not a zoom table.
    # Verification: real default-58552.styl and host sampler; no network at runtime.
    if day_path is not None:
        day = Path(day_path).read_bytes()
        chunks = chapters(day_path)
        header = decode_header(chunks[1])
        properties = decode_property_sets(chunks[20], header)
        styles = decode_styles(chunks[21], header, properties['psiBits'])['styles']
        keys = {437: 456, 438: 457, 439: 458, 440: 459, 1: 92, 202: 238}
        def named(name):
            found = [i for i, style in enumerate(styles) if style['name'] == name]
            if len(found) != 1: raise ValueError('Expected one ' + name)
            return found[0]
        ssao, sky = named('SSAO-ExploreDrive-Light'), named('Sky-Standard-Day')
        output[:4] = b'ISL2'
        output += hashlib.sha256(day).digest()
        for zoom in range(24):
            ao, colours = apply(ssao, zoom, set()), apply(sky, zoom, set())
            row = (ao[456], ao[457], ao.get(458, 1), *ao[459], *colours[92], *colours[238])
            output += struct.pack('<12f', *row)
    Path(output_path).write_bytes(output)
    if Path(output_path).read_bytes() != output:
        raise IOError('Scene asset readback differs')
    print(output[:4].decode(), len(output), 'bytes; styles', len(styles), 'sets', len(properties['sets']),
          'source SHA256', hashlib.sha256(source).hexdigest())


if __name__ == '__main__':
    if len(sys.argv) not in (4, 5):
        raise SystemExit('usage: generate_scene_lighting.py DECODER_DIR SCENE_STYL OUTPUT [DAY_STYL]')
    main(*sys.argv[1:])
