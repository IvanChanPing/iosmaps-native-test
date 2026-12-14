#!/usr/bin/env python3
"""Purpose: add iOS's per-icon POI label text colours to poi-ios-light-style.json ("icon_text_rgba").
iOS (VectorKit 24B156) colours a POI caption from its icon when the text style's PID 213 (LabelColorSource) is 5 or 6:
PointLabelFeature::textColor 0x1b6946244 -> iconPackColor 0x1b68f04c8 reads grl::IconImage +0xa9 (source 5) / +0xb3
(source 6), which IconImage::init copies from IconRenderer +0x65 / +0x61, which the IconRenderer ctor 0x1b64b104c copies
from the icon's InfoLayerData (layer type 4): grl property 0x26 = source 5, 0x2c = source 6 (InfoLayerData::decode
0x1b761eb04). This script reads those two RGBA values from Apple's Default_Icons iconconfigpack.
Invocation: one-off/regeneration, run on a machine with network:
  python3 .github/scripts/core_poi_text_colours.py <Default_Icons-30752.iconconfigpack>
  (GET https://gspe21-ssl.ls.apple.com/icon/Default_Icons-30752.iconconfigpack; manifest SHA-1 checked below.)
Contract: pack container = ResourcePack::decodeHeader 0x1b68cda44 (0x40 name, u16 chapter count, n x {u16 id, u64 off}),
chapter = {u64 raw, u64 zlib size (0 = stored)}; ch1 pack info (u16 version), ch0xb property sizes, ch0xf icon data
locations (IconConfigPack::decodeIconDataLocations 0x1b7630198), ch0x10 render items (decodeIconRenderItemIfNeeded
0x1b64bddd0); IconKey::decode 0x1b69142c0 (version>=3: u32 id, u16, u16, u8). Records' native_key [id,b,c,d] are looked
up in variation (d,b,c). null = no info layer (iOS then keeps the style fill).
Verification: CI core_artwork_check.py pins the resulting JSON hash; the app reads the field in CoreArtwork.
"""
import hashlib, json, struct, sys, zlib
from pathlib import Path

PACK_SHA1 = "da78b365acce1807a1aec6caa80f95310adc2577"   # manifest field 72 entry for Default_Icons-30752.iconconfigpack
JSON_PATH = Path("core-app/app/src/main/assets/poi-ios-light-style.json")

def chapter(data, offset):
    raw, packed = struct.unpack_from("<QQ", data, offset)
    body = data[offset + 16: offset + 16 + (packed or raw)]
    out = zlib.decompress(body) if packed else body
    assert len(out) == raw, "chapter size"
    return out

def main(pack_path):
    data = Path(pack_path).read_bytes()
    assert hashlib.sha1(data).hexdigest() == PACK_SHA1, "pack identity"
    assert data[:14] == b"ICONCONFIGPACK"
    count = struct.unpack_from("<H", data, 0x40)[0]
    chapters = {struct.unpack_from("<H", data, 0x42 + i * 10)[0]: struct.unpack_from("<Q", data, 0x44 + i * 10)[0]
                for i in range(count)}
    version = struct.unpack_from("<H", chapter(data, chapters[1]), 0)[0]
    assert version >= 3, "IconKey layout below version 3 not handled"
    info = chapter(data, chapters[0xB])
    sizes = {info[1 + 2 * i]: info[2 + 2 * i] for i in range(info[0])}   # group key -> value bytes
    locs = chapter(data, chapters[0xF])
    at, variations = 4, {}
    for _ in range(struct.unpack_from("<I", locs, 0)[0]):
        var, extra = locs[at], struct.unpack_from("<H", locs, at + 1)[0]
        third, offset = struct.unpack_from("<HI", locs, at + 3)
        variations[(var, extra, third)] = offset
        at += 9
    cache = {}
    def colours(key):
        variation = (key[3], key[1], key[2])
        if variation not in cache:
            block = chapter(data, chapters[0x10] + variations[variation] + 0x10)
            items, p = {}, 4
            for _ in range(struct.unpack_from("<I", block, 0)[0]):
                klen = struct.unpack_from("<I", block, p)[0]
                ikey = struct.unpack_from("<IHHB", block, p + 4)
                p += 4 + klen
                ilen = struct.unpack_from("<I", block, p)[0]
                item = block[p + 4: p + 4 + ilen]
                p += 4 + ilen
                q = 1 + 14 * item[0]
                layers = item[q]
                q += 1
                found = None
                for _ in range(layers):
                    kind, _index, length = struct.unpack_from("<HHI", item, q)
                    if kind == 4:   # InfoLayerData: u16 groups; {u16 key, u16 n, n x (u16 pid, value[sizes[key]])}
                        layer, r, values = item[q + 8: q + 8 + length], 2, {}
                        for _ in range(struct.unpack_from("<H", layer, 0)[0]):
                            group, n = struct.unpack_from("<HH", layer, r)
                            r += 4
                            for _ in range(n):
                                pid = struct.unpack_from("<H", layer, r)[0]
                                values[pid] = layer[r + 2: r + 2 + sizes[group]]
                                r += 2 + sizes[group]
                        found = [list(values[p]) if p in values else None for p in (0x26, 0x2C)]
                    q += 8 + length
                items[ikey] = found
            cache[variation] = items
        return cache[variation].get(tuple(key))
    style = json.loads(JSON_PATH.read_text())
    filled = 0
    for record in style["records"]:
        record["icon_text_rgba"] = colours(record["native_key"])
        filled += record["icon_text_rgba"] is not None
    assert style["configuration"] == [4, 0, 0], "export variation"   # (d,b,c) of every record key
    JSON_PATH.write_text(json.dumps(style, separators=(",", ":")))   # same compact form as the export
    print(f"icon text colours: {filled}/{len(style['records'])} records from pack version {version}")

if __name__ == "__main__":
    main(sys.argv[1])
