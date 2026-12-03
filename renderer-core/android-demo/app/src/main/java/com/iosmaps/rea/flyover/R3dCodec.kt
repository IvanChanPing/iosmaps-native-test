package com.iosmaps.rea.flyover

import org.tukaani.xz.LZMAInputStream
import java.io.ByteArrayInputStream

/**
 * R3dCodec — on-device decoder for Apple Flyover style-98 "R3D v2" tiles (+ the style-100 C3MM v2 height index).
 *
 * WHAT: turns one raw Apple tile body into the arrays the overlay draws: polygon mesh (positions, faces, UVs), the
 * HEIC texture atlas bytes, the tile georeference (R, ECEF t), and the vegetation "triangle splats" (3 xyz + 8
 * attribute floats per splat). Pure Kotlin/JVM (no Android classes) so the box can test it byte-for-byte.
 *
 * SOURCE / SPEC: a Kotlin port of the nmt3325 independent Python decoder (/tmp/iosmaps-claude/r3dresearch/codec:
 * nativefree_trico_size, _bytes (BYET + J byte lanes), _byet_jdescriptor, _huff_aligned (Huff816), _r3d_codec_streams
 * (container), _soup, _mesh_topology (CLERS), _mesh (parallelogram prediction, UV patches), _extract_heic, and
 * c3mm_v2_parser). Same arithmetic and the same validation failures; float conversions follow the Python exactly
 * (int -> float32, then float32 * double step rounded to float32). Normals are not decoded (the overlay is unlit).
 * Verification: box JVM test against the Python decoder on the same raw tiles (see FlyoverCodecCheck / journal).
 */
object R3dCodec {
    class R3dError(msg: String) : IllegalStateException(msg)

    private fun fail(msg: String): Nothing = throw R3dError(msg)

    // ---------------- little-endian helpers ----------------
    private fun u8(b: ByteArray, i: Int) = b[i].toInt() and 0xff
    private fun i32(b: ByteArray, i: Int) = u8(b, i) or (u8(b, i + 1) shl 8) or (u8(b, i + 2) shl 16) or (u8(b, i + 3) shl 24)
    private fun u32(b: ByteArray, i: Int) = i32(b, i).toLong() and 0xffffffffL
    private fun i64(b: ByteArray, i: Int): Long {
        var v = 0L
        for (k in 7 downTo 0) v = (v shl 8) or u8(b, i + k).toLong()
        return v
    }
    private fun f32(b: ByteArray, i: Int) = Float.fromBits(i32(b, i))
    private fun f64(b: ByteArray, i: Int) = Double.fromBits(i64(b, i))
    private fun leUnsigned(b: ByteArray, start: Int, width: Int): Long {
        var v = 0L
        for (k in width - 1 downTo 0) v = (v shl 8) or u8(b, start + k).toLong()
        return v
    }
    private fun ByteArray.sub(from: Int, to: Int): ByteArray {
        if (from < 0 || to > size || from > to) fail("slice out of range")
        return copyOfRange(from, to)
    }
    private fun popcount(b: ByteArray, from: Int = 0, to: Int = b.size): Int {
        var n = 0
        for (i in from until to) n += Integer.bitCount(b[i].toInt() and 0xff)
        return n
    }

    // ---------------- compact size (nativefree_trico_size.read_size) ----------------
    /** Returns value and next offset packed: [0] = value, [1] = next offset. */
    fun readSize(d: ByteArray, start: Int, end: Int = d.size): LongArray {
        if (start >= end) fail("Truncated size")
        val prefix = u8(d, start)
        if (prefix == 0xff) {
            if (start + 9 > end) fail("Truncated extended size")
            return longArrayOf(leUnsigned(d, start + 1, 8), (start + 9).toLong())
        }
        var width = 1
        while (width < 8 && (prefix and (1 shl (width - 1))) != 0) width++
        if (start + width > end) fail("Truncated compact size")
        val raw = leUnsigned(d, start, width)
        return longArrayOf(raw ushr width, (start + width).toLong())
    }
    private fun sizeInt(v: Long): Int { if (v < 0 || v > Int.MAX_VALUE) fail("size out of range"); return v.toInt() }

    // ---------------- Huff816 (nativefree_huff_aligned) ----------------
    private class WordBits(val data: ByteArray, var pos: Int = 0) {
        fun read(n: Int): Long {
            if (n < 0 || n > 32) fail("invalid bit width")
            if (pos.toLong() + n > data.size.toLong() * 8) fail("truncated word-bit stream")
            var out = 0L
            var remaining = n
            while (remaining > 0) {
                val word = pos / 32; val offset = pos % 32; val start = word * 4
                if (start + 4 > data.size) fail("partial uint32 word")
                val value = (data[start].toLong() and 0xff) or ((data[start + 1].toLong() and 0xff) shl 8) or
                    ((data[start + 2].toLong() and 0xff) shl 16) or ((data[start + 3].toLong() and 0xff) shl 24)
                val take = minOf(remaining, 32 - offset)
                out = (out shl take) or ((value ushr (32 - offset - take)) and ((1L shl take) - 1))
                pos += take; remaining -= take
            }
            return out
        }
        fun alignWord() { pos = (pos + 31) and 31.inv() }
    }

    private fun decodeSymbols(data: ByteArray, width: Int, count: Int): ByteArray {
        if (count < 0 || count > 20_000_000) fail("unreasonable output count")
        if (data.size < 4) fail("truncated Huff816 header")
        val hdr = u32(data, 0)
        if ((hdr and 0x7f0000ffL) != 0x61000002L) fail("unsupported Huff816 marker ${hdr.toString(16)}")
        val bytesPer = width / 8
        if ((hdr and 0x80000000L) != 0L) {
            if (data.size != 4 + count * bytesPer) fail("literal length differs from requested output")
            return data.sub(4, data.size)
        }
        // parse_table
        val table = data.sub(4, data.size)
        if (width != 8 && width != 16) fail("width must be 8 or 16")
        val r = WordBits(table)
        val n = (r.read(width) + 1).toInt()
        if (n > (1 shl width)) fail("invalid symbol count")
        val lenWidth = r.read(3).toInt()
        val codes = LongArray(n); val bitsArr = IntArray(n); val syms = IntArray(n)
        var symbol = 0L
        for (i in 0 until n) {
            val bits: Int; val code: Long
            if (lenWidth != 0) {
                bits = (r.read(lenWidth) + 1).toInt(); code = r.read(bits)
            } else {
                bits = if (n == 2) 1 else 0; code = if (n == 2) r.read(1) else 0
            }
            if (r.read(1) != 0L) {
                symbol = if (r.read(1) != 0L) r.read(width) else symbol + r.read(width / 2)
            }
            codes[i] = code; bitsArr[i] = bits; syms[i] = symbol.toInt()
            symbol += 1
            if (symbol > (1L shl width) && i != n - 1) fail("symbol range exceeds word width")
        }
        r.alignWord()
        if (r.pos > table.size * 8) fail("table alignment exceeds input")
        val at = r.pos / 8
        // build_tree (array form): node 0 = root; child0/child1 = -1 none; leaf symbol >= 0
        var constant = -1
        val c0 = IntArray(1 + bitsArr.sum() + 1) { -1 }; val c1 = IntArray(c0.size) { -1 }; val leaf = IntArray(c0.size) { -1 }
        var nodes = 1
        for (e in 0 until n) {
            if (bitsArr[e] == 0) {
                if (n != 1) fail("zero-length code with multiple symbols")
                constant = syms[e]; break
            }
            var node = 0
            for (shift in bitsArr[e] - 1 downTo 0) {
                if (leaf[node] >= 0) fail("prefix conflict")
                val bit = ((codes[e] ushr shift) and 1L).toInt()
                val arr = if (bit == 0) c0 else c1
                if (arr[node] < 0) { arr[node] = nodes++ }
                node = arr[node]
            }
            if (leaf[node] >= 0 || c0[node] >= 0 || c1[node] >= 0) fail("duplicate code or prefix conflict")
            leaf[node] = syms[e]
        }
        val vals = IntArray(count)
        val consumed: Int
        if (constant >= 0) {
            java.util.Arrays.fill(vals, constant); consumed = 0
        } else {
            consumed = decodeEntropy(data, 4 + at, count, c0, c1, leaf, bitsArr.max(), vals)
        }
        val entropySize = data.size - (4 + at)
        if (entropySize != (consumed + 31) / 32 * 4) fail("entropy length differs from exact symbol consumption")
        val padding = WordBits(data.sub(4 + at, data.size), consumed)
        while (padding.pos < entropySize * 8) {
            if (padding.read(minOf(32, entropySize * 8 - padding.pos)) != 0L) fail("nonzero entropy padding")
        }
        val out = ByteArray(count * bytesPer)
        if (width == 8) for (k in 0 until count) out[k] = vals[k].toByte()
        else for (k in 0 until count) { out[2 * k] = vals[k].toByte(); out[2 * k + 1] = (vals[k] ushr 8).toByte() }
        return out
    }

    /**
     * Fast entropy decode (2026-12-02, profiled on the box: the old loop called WordBits.read(1) per BIT, rebuilding a
     * 32-bit word from 4 bytes each time = ~35% of R3D decode CPU). Same bit order (MSB-first inside little-endian 32-bit
     * words), same output, same failures: a LUT_BITS-bit table resolves short codes in one lookup (filled by walking the
     * same code tree), longer codes continue down the tree from the table's node, and anything unusual (stream end, an
     * unmatched prefix) drops to the original bit-by-bit walk so the original checks and messages still apply.
     * Returns the number of bits consumed (as WordBits.pos did).
     */
    private fun decodeEntropy(data: ByteArray, from: Int, count: Int, c0: IntArray, c1: IntArray, leaf: IntArray,
                              maxBits: Int, out: IntArray): Int {
        val nBytes = data.size - from
        val words = IntArray(nBytes / 4) {
            val s = from + 4 * it
            (data[s].toInt() and 0xff) or ((data[s + 1].toInt() and 0xff) shl 8) or ((data[s + 2].toInt() and 0xff) shl 16) or ((data[s + 3].toInt() and 0xff) shl 24)
        }
        val availBits = words.size.toLong() * 32
        val lutBits = maxBits.coerceIn(1, 10)
        // entry: leaf -> (symbol shl 5) or length (length 1..lutBits); internal node at depth lutBits -> -(node + 2);
        // unmatched prefix -> -1 (slow path reproduces the failure).
        val lut = IntArray(1 shl lutBits) { -1 }
        fun fill(node: Int, depth: Int, prefix: Int) {
            if (leaf[node] >= 0) {
                val lo = prefix shl (lutBits - depth); val hi = (prefix + 1) shl (lutBits - depth)
                val e = (leaf[node] shl 5) or depth
                for (i in lo until hi) lut[i] = e
                return
            }
            if (depth == lutBits) { lut[prefix] = -(node + 2); return }
            if (c0[node] >= 0) fill(c0[node], depth + 1, prefix shl 1)
            if (c1[node] >= 0) fill(c1[node], depth + 1, (prefix shl 1) or 1)
        }
        fill(0, 0, 0)
        fun bitAt(p: Long): Int = (words[(p ushr 5).toInt()] ushr (31 - (p and 31).toInt())) and 1
        var pos = 0L
        val slow = WordBits(data.sub(from, data.size))
        for (k in 0 until count) {
            var node = -1
            if (pos + lutBits <= availBits) {
                val w = (pos ushr 5).toInt(); val off = (pos and 31).toInt()
                val hi = words[w].toLong() and 0xffffffffL
                val lo = if (w + 1 < words.size) words[w + 1].toLong() and 0xffffffffL else 0L
                val peek = ((((hi shl 32) or lo) shl off) ushr (64 - lutBits)).toInt()
                val e = lut[peek]
                if (e >= 0) { out[k] = e ushr 5; pos += e and 31; continue }
                if (e <= -2) { node = -e - 2; pos += lutBits }
            }
            if (node < 0) {                       // original bit-by-bit walk (exact old behaviour and messages)
                slow.pos = pos.toInt(); node = 0
                while (leaf[node] < 0) {
                    val bit = slow.read(1).toInt()
                    val next = if (bit == 0) c0[node] else c1[node]
                    if (next < 0) fail("unmatched entropy code")
                    node = next
                }
                out[k] = leaf[node]; pos = slow.pos.toLong(); continue
            }
            while (leaf[node] < 0) {                // long code: continue down the tree from the table's node
                if (pos + 1 > availBits) { slow.pos = pos.toInt(); slow.read(1) }   // raises the original truncation failure
                val next = if (bitAt(pos) == 0) c0[node] else c1[node]
                if (next < 0) fail("unmatched entropy code")
                node = next; pos++
            }
            out[k] = leaf[node]
        }
        return pos.toInt()
    }

    // ---------------- BYET / J byte lanes (nativefree_bytes, nativefree_byet_jdescriptor) ----------------
    private fun decodeHuff(srcIn: ByteArray, count: Int, width: Int): ByteArray {
        var src = srcIn
        if (src.size < 4) fail("Truncated Huff dispatch")
        val marker = u32(src, 0)
        if (marker == 0x24000000L) {
            if (src.size < 20) fail("Truncated single-stream Huff envelope")
            src = src.sub(16, src.size)
        } else if ((marker and 0xffff00ffL) == 0x24000000L) {
            val stages = ((marker ushr 8) and 255).toInt()
            val prefixes = ArrayList<ByteArray>(); val tails = ArrayList<Long>()
            var size = u32(src, 4); var tail = i64(src, 8)
            var at = 16
            for (s in 0 until stages) {
                if (size < 4 || at + size + 12 > src.size) fail("Truncated Huff chain prefix")
                prefixes.add(src.sub(at, at + size.toInt())); tails.add(tail)
                at += size.toInt()
                size = u32(src, at); tail = i64(src, at + 4)
                at += 12
            }
            if (size + tail != (src.size - at).toLong()) fail("Huff chain final length mismatch")
            var decoded = decodeSymbols(src.sub(at, src.size), 8, sizeInt(tails.last()))
            for (i in stages - 1 downTo 0) {
                decoded = decodeSymbols(prefixes[i] + decoded, if (i == 0) width else 8,
                    if (i == 0) count else sizeInt(tails[i - 1]))
            }
            return decoded
        }
        return decodeSymbols(src, width, count)
    }

    /** Returns packed lane values (count * stride bytes). */
    private fun decodeLane(src: ByteArray, kind: Int, count: Int): ByteArray {
        if (count <= 0 || count > 20_000_000) fail("Invalid byte-plane record count")
        if (kind == 0) {
            if (src.size != count) fail("Raw byte-plane length mismatch")
            return src
        }
        if (kind !in 1..6) fail("Unknown byte-plane predictor")
        val width = if (kind >= 4) 16 else 8
        val stride = width / 8
        val values: IntArray
        var bitmap = ByteArray(0)
        if (src.size < stride) {
            if (src.isNotEmpty()) fail("Truncated constant lane")
            values = intArrayOf(0)
        } else if (src.size == stride) {
            values = intArrayOf(leUnsigned(src, 0, stride).toInt())
        } else {
            var r = readSize(src, 0)
            val symbols = r[0]; var at = r[1].toInt()
            if (symbols < 1 || symbols > count) fail("Lane symbol count exceeds output count")
            if (symbols > 1) {
                r = readSize(src, at); val end = at.toLong().let { r[1] + r[0] }
                at = r[1].toInt()
                if (end > src.size) fail("Lane bitmap Huff block exceeds input")
                bitmap = decodeHuff(src.sub(at, end.toInt()), (count + 6) / 8, 8)
                at = end.toInt()
            }
            r = readSize(src, at)
            val end = r[1] + r[0]; at = r[1].toInt()
            if (end != src.size.toLong()) fail("Lane values do not cover input")
            val raw = decodeHuff(src.sub(at, src.size), symbols.toInt(), width)
            values = IntArray(symbols.toInt()) { if (width == 8) raw[it].toInt() and 0xff else (raw[2 * it].toInt() and 0xff) or ((raw[2 * it + 1].toInt() and 0xff) shl 8) }
        }
        val mask = (1 shl width) - 1
        var value = values[0]
        val out = ByteArray(count * stride)
        fun put(i: Int, v: Int) { out[i * stride] = v.toByte(); if (stride == 2) out[i * stride + 1] = (v ushr 8).toByte() }
        put(0, value)
        if (values.size == 1) {
            val fill = if (kind == 2 || kind == 5) 0 else value
            for (i in 1 until count) put(i, fill)
            return out
        }
        val table = if (kind == 2 || kind == 5) IntArray(1 shl width) else null
        var cursor = 1; var sign = 0
        for (i in 0 until count - 1) {
            val bit = (u8(bitmap, i / 8) ushr (i % 8)) and 1
            when (kind) {
                3, 6 -> {
                    if (cursor >= values.size) fail("Not enough delta symbols")
                    var delta = values[cursor++]
                    if (sign != bit) delta = -delta
                    sign = sign xor bit
                    value = (value + delta) and mask
                }
                1, 4 -> if (bit != 0) {
                    if (cursor >= values.size) fail("Not enough transition symbols")
                    value = values[cursor++]
                }
                else -> {
                    val successor: Int
                    if (bit != 0) {
                        if (cursor >= values.size) fail("Not enough predictor symbols")
                        successor = values[cursor++]; table!![value] = successor
                    } else successor = table!![value]
                    value = successor
                }
            }
            put(i + 1, value)
        }
        if (cursor != values.size) fail("Unused lane symbols")
        return out
    }

    private class LaneDesc(val lane: Int, var kind: Int, val bytes: Int, var offset: Int = 0)

    private fun splitJ(src: ByteArray, lanes: Int): List<LaneDesc> {
        if (lanes !in intArrayOf(1, 4, 8, 12, 32)) fail("Expect 1/4/8/12/32 byte lanes")
        val b1 = (lanes + 7) / 8
        if (src.size < b1) fail("Truncated J active-lane bitmap")
        val mask = leUnsigned(src, 0, b1)
        if (lanes < 64 && (mask ushr lanes) != 0L) fail("J active bitmap has out-of-range lane bits")
        val active = java.lang.Long.bitCount(mask)
        if (active == 0) {
            if (src.size != b1) fail("Trailing bytes after zero J bitmap")
            return List(lanes) { LaneDesc(it, 1, 0, b1) }
        }
        val b2 = (2 * (active - 1) + 7) / 8
        if (src.size < b1 + b2) fail("Truncated J token bitmap")
        val mask2 = java.math.BigInteger(1, src.sub(b1, b1 + b2).reversedArray())
        var cursor = b1 + b2; var bitpos = 0; var previous = -1
        val d = ArrayList<LaneDesc>()
        for (index in 0 until lanes) {
            if ((mask ushr index) and 1L == 0L) { d.add(LaneDesc(index, 1, 0)); continue }
            val kind: Int; val length: Int
            if (previous < 0) {
                if (cursor >= src.size) fail("Truncated first J lane type")
                kind = u8(src, cursor++)
                val r = readSize(src, cursor); length = sizeInt(r[0]); cursor = r[1].toInt()
            } else {
                if (mask2.testBit(bitpos)) {
                    if (cursor >= src.size) fail("Truncated J lane type")
                    kind = u8(src, cursor++)
                } else kind = d[previous].kind
                bitpos++
                if (mask2.testBit(bitpos)) {
                    val r = readSize(src, cursor); length = sizeInt(r[0]); cursor = r[1].toInt()
                } else length = d[previous].bytes
                bitpos++
            }
            if (kind > 6) fail("Unsupported J kind $kind, descriptor $index")
            d.add(LaneDesc(index, kind, length))
            if ((kind == 4 || kind == 6) && index > 0) d[index - 1].kind = kind
            previous = index
        }
        if (bitpos != 2 * (active - 1)) fail("J control bitmap not consumed exactly")
        for (desc in d) {
            if (desc.bytes > src.size - cursor) fail("J lane ${desc.lane} extends beyond compressed bytes")
            desc.offset = cursor; cursor += desc.bytes
        }
        if (cursor != src.size) fail("J leftover ${src.size - cursor} bytes after lane directory")
        return d
    }

    private fun decodeJ(src: ByteArray, count: Int, lanes: Int): ByteArray {
        val out = ByteArray(count * lanes)
        var pending = false
        for (d in splitJ(src, lanes)) {
            val lane = d.lane; val kind = d.kind
            if (kind == 4 || kind == 5 || kind == 6) {
                if (lane % 2 == 0) {
                    if (d.bytes != 0) fail("Paired lane has unexpected first payload")
                    pending = true; continue
                }
                if (!pending && kind != 5) fail("Missing paired first lane")
                pending = false
                val dec = decodeLane(src.sub(d.offset, d.offset + d.bytes), kind, count)
                for (i in 0 until count) { out[i * lanes + lane - 1] = dec[2 * i]; out[i * lanes + lane] = dec[2 * i + 1] }
            } else {
                if (pending) fail("Incomplete paired lane")
                if (d.bytes == 0) { if (kind != 1) fail("Unexpected empty active byte lane"); continue }
                val dec = decodeLane(src.sub(d.offset, d.offset + d.bytes), kind, count)
                for (i in 0 until count) out[i * lanes + lane] = dec[i]
            }
        }
        if (pending) fail("Unterminated paired lane")
        return out
    }

    fun decodeByet(src: ByteArray, count: Int, lanes: Int): ByteArray {
        if (count < 0 || lanes !in intArrayOf(1, 4, 8, 12, 32)) fail("Invalid BYET shape")
        val total = count.toLong() * lanes
        if (total > 128L * 1024 * 1024) fail("BYET output exceeds 128 MiB limit")
        if (src.size.toLong() == total) return src
        if (src.isEmpty()) fail("Empty BYET block")
        var mode = u8(src, 0)
        var data = src.sub(1, src.size)
        for (flag in intArrayOf(8, 4)) {
            if (mode and flag == 0) continue
            val n: Int; var at: Int
            if (mode == flag) { n = total.toInt(); at = 0 } else { val r = readSize(data, 0); n = sizeInt(r[0]); at = r[1].toInt() }
            if (n <= 0 || n > maxOf(total, 1_000_000L)) fail("BYET intermediate length exceeds limit")
            var end = at + (n + 7) / 8
            if (end > data.size) fail("Truncated BYET transition bitmap")
            val bmFrom = at; val bmTo = end
            val bits = popcount(data, bmFrom, bmTo)
            if (n > 64) {
                val r = readSize(data, end)
                if (r[0] != bits.toLong()) fail("BYET transition literal count mismatch")
                end = r[1].toInt()
            }
            val payloadFrom = end
            if (data.size - payloadFrom != bits) fail("BYET transition payload length mismatch")
            val table = ByteArray(256)
            var previous = 0; var cursor = 0
            val unpacked = ByteArray(n)
            for (i in 0 until n) {
                val value: Int
                if ((u8(data, bmFrom + i / 8) ushr (i % 8)) and 1 != 0) {
                    if (cursor >= bits) fail("Truncated BYET transition payload")
                    value = u8(data, payloadFrom + cursor); cursor++
                    if (flag == 4 && i != 0) table[previous] = value.toByte()
                } else value = if (flag == 8) previous else table[previous].toInt() and 0xff
                unpacked[i] = value.toByte(); previous = value
            }
            val paddingLiterals = if (n % 8 != 0) Integer.bitCount(u8(data, bmTo - 1) ushr (n % 8)) else 0
            if (cursor + paddingLiterals != bits) fail("Unused BYET transition bytes")
            data = unpacked
            mode = mode and flag.inv()
        }
        if (mode and 2 != 0) {
            val n: Int; var at = 0
            if (mode == 2) n = total.toInt() else { val r = readSize(data, 0); n = sizeInt(r[0]); at = r[1].toInt() }
            val r = readSize(data, at)
            if (r[1].toInt() != data.size || n <= 0 || n > maxOf(total, 1_000_000L)) fail("Invalid BYET constant bytes")
            val v = r[0]
            data = ByteArray(n) { if (it < 8) (v ushr (8 * it)).toByte() else 0 }
            mode = mode and 2.inv()
        }
        if (mode == 0x80) {
            if (data.size < 2 || data[0] != 'J'.code.toByte() || data[1] != 0.toByte()) fail("Unknown nested BYET compressor")
            return decodeJ(data.sub(2, data.size), count, lanes)
        }
        if (mode != 0) fail("Unsupported BYET flags 0x${mode.toString(16)}")
        if (data.size.toLong() != total) fail("BYET output length mismatch")
        return data
    }

    // ---------------- container (nativefree_r3d_codec_streams.dissect) ----------------
    private val MAGIC = byteArrayOf(0x3d, 0x96.toByte(), 0x59, 0x2e)
    fun isR3d(b: ByteArray) = b.size >= 128 && b[0] == MAGIC[0] && b[1] == MAGIC[1] && b[2] == MAGIC[2] && b[3] == MAGIC[3]

    private fun leb(b: ByteArray, p0: Int, end: Int): LongArray {
        var n = 0L; var p = p0
        for (i in 0 until 10) {
            if (p >= end) fail("Truncated ULEB")
            val x = u8(b, p++)
            if (i == 9 && x > 1) fail("Overflow ULEB")
            n = n or ((x and 127).toLong() shl (i * 7))
            if (x < 128) return longArrayOf(n, p.toLong())
        }
        fail("Varint too long")
    }
    /** TLV fields: list of (tag, pos, length). */
    private fun tlv(b: ByteArray, start: Int, end: Int): List<IntArray> {
        val out = ArrayList<IntArray>(); var p = start
        while (p < end) {
            var r = leb(b, p, end); val tag = r[0].toInt(); p = r[1].toInt()
            r = leb(b, p, end); val len = r[0]; p = r[1].toInt()
            if (len > end - p) fail("TLV out-of-bounds: tag=$tag length=$len at=$p")
            out.add(intArrayOf(tag, p, len.toInt())); p += len.toInt()
        }
        return out
    }
    private fun tags(f: List<IntArray>) = f.map { it[0] }

    class Streams(val soupOff: Int, val soupLen: Int, val splats: Long, val meshOff: Int, val meshLen: Int,
                  val frame0: Int, val frame0Len: Int, val frame1: Int, val frame1Len: Int)

    fun dissect(b: ByteArray): Streams {
        if (!isR3d(b)) fail("Not R3D v2")
        if (i32(b, 4) != 2 || u8(b, 8) != 1 || u8(b, 9) != 2 || u8(b, 10) != 0) fail("R3D v2 header mismatch")
        val top = tlv(b, 11, b.size)
        if (tags(top) != listOf(1, 2, 3)) fail("Unexpected TLV tags ${tags(top)}")
        val majorA = tlv(b, top[0][1] + 1, top[0][1] + top[0][2])
        if (tags(majorA) != listOf(1, 1, 4, 2, 3)) fail("Unexpected TLV tags ${tags(majorA)}")
        val majorB = tlv(b, top[1][1] + 1, top[1][1] + top[1][2])
        if (tags(majorB) != listOf(1, 1, 2, 3) && tags(majorB) != listOf(1, 1, 2)) fail("Unexpected mesh/texture TLV tags")
        val hasMaterial = majorB.size == 4
        if (hasMaterial && tags(tlv(b, majorB[3][1], majorB[3][1] + majorB[3][2])) != listOf(1, 3, 5, 6, 8))
            fail("Unexpected texture TLV tags")
        val soupOff = majorA[4][1]; val soupLen = majorA[4][2]
        val meshOff = majorB[2][1]; val meshLen = majorB[2][2]
        if (!hasMaterial && (meshLen <= 20 || b[meshOff + 20].toInt() != 0)) fail("Nonempty polygon mesh has no texture container")
        if (u32(b, soupOff) != 0x07c922d1L || u32(b, meshOff) != 0x246621e1L) fail("Unexpected TRICO stream magic")
        if (i32(b, soupOff + 4) != 1 || i32(b, meshOff + 4) != 3) fail("Unknown TRICO stream version")
        val n = i64(b, soupOff + 8); val channels = i32(b, soupOff + 16)
        if (n == 0L) return Streams(soupOff, soupLen, 0, meshOff, meshLen, 0, 0, 0, 0)
        if (channels != 8) fail("Unknown number of R3D Splat channels $channels")
        for (k in 0 until 9) { val q = f32(b, soupOff + 20 + 4 * k); if (!(q > 0.000001f && q < 10f)) fail("Implausible native quantization coefficients") }
        for (k in 0 until 3) { val q = f32(b, meshOff + 8 + 4 * k); if (!(q > 0.000001f && q < 10f)) fail("Implausible native quantization coefficients") }
        if (n <= 0 || n > 10_000_000) fail("Invalid soup point count")
        val soup = b.sub(soupOff, soupOff + soupLen)
        var r = readSize(soup, 56); val f0len = sizeInt(r[0]); val f0 = r[1].toInt(); val f0end = f0 + f0len
        if (f0end > soup.size) fail("TRICO splat block 0 exceeds stream")
        r = readSize(soup, f0end); val f1len = sizeInt(r[0]); val f1 = r[1].toInt(); val f1end = f1 + f1len
        if (f1end != soup.size) fail("TRICO splat frames do not cover stream")
        if (u8(soup, f0) != 0x25 || u8(soup, f0 + 1) != 0 || u8(soup, f1) != 0x25 || u8(soup, f1 + 1) != 0) fail("Unexpected BYET quantized float block magic")
        for ((start, end) in listOf(f0 to f0end, f1 to f1end)) {
            val h = readSize(soup, start + 2, end)
            val compressed = h[1].toInt() + sizeInt(h[0])
            if (compressed + 3 > end) fail("Truncated BYET compressed payload")
            val mode = u8(soup, compressed); val marker = u8(soup, compressed + 1) or (u8(soup, compressed + 2) shl 8)
            if (mode != 0x80 || marker != 0x004a) fail("Unrecognized BYET compression mode")
        }
        return Streams(soupOff, soupLen, n, meshOff, meshLen, f0, f0len, f1, f1len)
    }

    // ---------------- splat soup (nativefree_soup) ----------------
    class Soup(val count: Int, val xyz: FloatArray, val attrs: FloatArray)

    private fun decodeQuantized(src: ByteArray, count: Int, channels: Int, steps: FloatArray): FloatArray {
        if (src.size < 2 || u8(src, 0) != 0x25 || u8(src, 1) != 0) fail("Unknown quantized BYET header")
        val r = readSize(src, 2); val end = r[1].toInt() + sizeInt(r[0])
        if (end >= src.size || steps.size != channels) fail("Invalid quantized BYET origin length/shape")
        val o = decodeByet(src.sub(r[1].toInt(), end), channels, 4)
        val origins = IntArray(channels) { i32(o, 4 * it) }
        val ints = decodeByet(src.sub(end, src.size), count, channels * 4)
        val out = FloatArray(count * channels)
        for (i in 0 until count * channels) {
            val delta = i32(ints, 4 * i)
            if (delta == -1 || delta == -2 || delta == -3) {
                out[i] = Float.fromBits(when (delta) { -1 -> 0x7fc00000; -2 -> 0xff800000.toInt(); else -> 0x7f800000 }); continue
            }
            val ch = i % channels
            val value = delta.toLong() + origins[ch]
            if (value < Int.MIN_VALUE || value > Int.MAX_VALUE) fail("Quantized coordinate integer overflow")
            out[i] = (value.toFloat().toDouble() * steps[ch].toDouble()).toFloat()
        }
        return out
    }

    fun decodeSoup(raw: ByteArray, s: Streams = dissect(raw)): Soup {
        if (s.splats == 0L) return Soup(0, FloatArray(0), FloatArray(0))
        val count = s.splats.toInt()
        val steps = FloatArray(9) { f32(raw, s.soupOff + 20 + 4 * it) }
        val a0 = s.soupOff + s.frame0; val a1 = s.soupOff + s.frame1
        val xyz = decodeQuantized(raw.sub(a0, a0 + s.frame0Len), 3 * count, 3, floatArrayOf(steps[0], steps[0], steps[0]))
        val attrs = decodeQuantized(raw.sub(a1, a1 + s.frame1Len), count, 8, steps.copyOfRange(1, 9))
        return Soup(count, xyz, attrs)
    }

    // ---------------- mesh topology (nativefree_mesh_topology) ----------------
    private fun readSigned(src: ByteArray, at0: Int): LongArray {
        var at = at0
        if (at >= src.size) fail("Truncated TRICO signed integer")
        val first = u8(src, at++)
        var value = (first and 63).toLong()
        var cont = first and 64
        var shift = 6
        for (k in 0 until 9) {
            if (cont == 0) return longArrayOf(if (first and 128 != 0) -value else value, at.toLong())
            if (at >= src.size) fail("Truncated TRICO signed integer tail")
            val byte = u8(src, at++)
            value = value or ((byte and 127).toLong() shl shift)
            cont = byte and 128
            shift += 7
        }
        fail("TRICO signed integer overflow")
    }
    private fun readBlock(src: ByteArray, at: Int, count: Int, lanes: Int): Pair<ByteArray, Int> {
        if (count == 0) return ByteArray(0) to at
        val r = readSize(src, at); val begin = r[1].toInt(); val end = begin.toLong() + r[0]
        if (end > src.size) fail("TRICO BYET block exceeds input")
        return decodeByet(src.sub(begin, end.toInt()), count, lanes) to end.toInt()
    }
    private fun nextCorner(c: Int) = c / 3 * 3 + (c + 1) % 3
    private fun prevCorner(c: Int) = c / 3 * 3 + (c + 2) % 3

    private class Topology(val faces: IntArray, val opposite: IntArray, val vertices: Int, val faceCount: Int, val next: Int)

    private fun rebuildTopology(faceCount: Int, tokens: ByteArray, ints: IntArray): Triple<IntArray, IntArray, Int> {
        if (ints.size < 4 || ints[0] != 0x5a4c0000) fail("Unknown TRICO topology header")
        if (ints[1] != faceCount || (ints.size - 4) % 2 != 0) fail("Topology face count/pair length mismatch")
        val vertices = ints[ints.size - 2]; var boundaries = ints[ints.size - 1]
        if (vertices <= 0 || vertices.toLong() > faceCount.toLong() * 3 || boundaries < 0 || boundaries > faceCount) fail("Invalid topology vertex/boundary count")
        val corners = 3 * faceCount
        val opposite = IntArray(corners) { -1 }; val faces = IntArray(corners) { -1 }
        var i = 2
        while (i < ints.size - 2) {
            val a = ints[i]; val b = ints[i + 1]
            if (a >= corners || b >= corners) fail("Boundary corner pair out of range")
            if (a >= 0) opposite[a] = b
            if (b >= 0) opposite[b] = a
            i += 2
        }
        val bitmapBytes = (faceCount + 7) / 8
        if (tokens.size < bitmapBytes) fail("Truncated CLERS bitmap")
        val extraFrom = bitmapBytes; val extraLen = tokens.size - bitmapBytes
        val codes = IntArray(faceCount + 2); var nCodes = 0
        val starts = IntArray(faceCount + 1)
        var depth = 0; var component = 0; var extraAt = 0; var bitAt = 0
        fun append(c: Int) { if (nCodes >= codes.size) fail("CLERS component structure incomplete"); codes[nCodes++] = c }
        if (boundaries == 0) append(8)
        while (nCodes < faceCount) {
            val at = nCodes
            val code: Int
            if ((u8(tokens, bitAt / 8) ushr (bitAt % 8)) and 1 != 0) {
                if (extraAt / 4 >= extraLen) fail("Truncated CLERS two-bit tokens")
                code = 4 or ((u8(tokens, extraFrom + extraAt / 4) ushr (extraAt % 4 * 2)) and 3)
                extraAt++
            } else code = 0
            bitAt++
            append(code)
            if (code == 7) {
                if (depth != 0) depth--
                else {
                    component++
                    if (nCodes < faceCount) {
                        if (component < boundaries) starts[component] = nCodes else append(8)
                    }
                }
            } else if (code == 4 && opposite[3 * at + 2] == -1) depth++
        }
        if (depth != 0 || nCodes != faceCount) fail("CLERS component structure incomplete")
        var counter = vertices - 1
        val saved = ArrayList<Int>()
        var triangle = faceCount - 1

        fun link(a: Int, b: Int) {
            if (a >= 0) { if (a >= corners) fail("Topology link out of range"); opposite[a] = b }
            if (b >= 0) { if (b >= corners) fail("Topology link out of range"); opposite[b] = a }
        }
        fun closeStar(corner: Int, vertex: Int) {
            var current = corner
            for (k in 0..corners) {
                val terminal = prevCorner(current)
                faces[nextCorner(current)] = vertex
                val adjacent = opposite[terminal]
                if (adjacent < 0 || adjacent == corner) { link(terminal, corner); return }
                current = adjacent
            }
            fail("Nonterminating topology star")
        }
        fun readBoundary(corner: Int) {
            var current = nextCorner(corner)
            var found = false
            for (k in 0..corners) {
                val terminal = nextCorner(current)
                val adjacent = opposite[terminal]
                if (adjacent < 0) { current = terminal; found = true; break }
                current = adjacent
            }
            if (!found) fail("Nonterminating boundary entry")
            for (k in 0..corners) {
                faces[nextCorner(current)] = counter
                current = prevCorner(current)
                var inner = false
                for (m in 0..corners) {
                    val adjacent = opposite[current]
                    if (adjacent < 0) { inner = true; break }
                    current = adjacent
                    faces[nextCorner(current)] = counter
                    current = prevCorner(current)
                }
                if (!inner) fail("Nonterminating boundary star")
                counter--
                if (faces[nextCorner(current)] != -1) return
            }
            fail("Nonterminating boundary ring")
        }
        fun startsAt(idx: Int) = starts[if (idx < 0) starts.size + idx else idx]   // Python negative index

        if (component == 0) fail("CLERS has no completed component")
        while (component > 0) {
            component--
            var previous = -1
            while (component >= boundaries || (component >= 0 && triangle >= startsAt(component))) {
                if (triangle < 0) fail("CLERS component underflow")
                val corner = 3 * triangle
                val code = codes[triangle]
                when (code) {
                    0, 4, 6 -> link(previous, corner + 1)
                    5 -> link(previous, corner + 2)
                    7 -> if (previous > 0) saved.add(previous)
                    8 -> link(previous, corner)
                    else -> fail("Unknown CLERS code")
                }
                if (code == 0) {
                    closeStar(corner + 2, counter); counter--
                } else if (code == 4) {
                    val other = opposite[corner + 2]
                    if (other == -1) {
                        if (saved.isEmpty()) fail("CLERS split stack underflow")
                        link(corner + 2, saved.removeAt(saved.size - 1))
                    } else if (other <= -2) {
                        link(corner + 2, -other)
                        var current = corner + 2
                        var done = false
                        for (k in 0..corners) {
                            val terminal = nextCorner(current)
                            current = opposite[terminal]
                            if (current < 0) { readBoundary(terminal); done = true; break }
                        }
                        if (!done) fail("Nonterminating split boundary")
                    }
                } else if (code == 8) {
                    closeStar(corner + 1, counter - 2)
                    closeStar(corner + 2, counter - 1)
                    closeStar(corner, counter)
                    counter -= 3
                    component--
                }
                previous = corner
                triangle--
            }
            if (boundaries != 0) {
                readBoundary(3 * startsAt(component) + 1)
                boundaries--
            }
        }
        if (counter != -1 || faces.any { it < 0 || it >= vertices }) fail("Topology reconstruction did not assign all vertices")
        return Triple(faces, opposite, vertices)
    }

    private fun decodeTopology(src: ByteArray, at0: Int = 20): Topology {
        var r = readSigned(src, at0); val faceCount = r[0]; var at = r[1].toInt()
        r = readSigned(src, at); val tokenBytes = r[0]; at = r[1].toInt()
        r = readSigned(src, at); val integerCount = r[0]; at = r[1].toInt()
        if (faceCount < 0 || faceCount > 10_000_000 || tokenBytes < (faceCount + 7) / 8) fail("Invalid TRICO topology sizes")
        val fc = faceCount.toInt()
        val firstCount = (fc + 7) / 8
        val (bitmap, a1) = readBlock(src, at, firstCount, 1)
        val (extra, a2) = readBlock(src, a1, (tokenBytes - firstCount).toInt(), 1)
        val (header, a3) = readBlock(src, a2, integerCount.toInt(), 4)
        val ints = IntArray(header.size / 4) { i32(header, 4 * it) }
        if (fc == 0) {
            if (tokenBytes != 0L || !ints.contentEquals(intArrayOf(0x5a4c0000, 0, 0, 0))) fail("Invalid empty mesh topology")
            return Topology(IntArray(0), IntArray(0), 0, 0, a3)
        }
        val (faces, opposite, vertices) = rebuildTopology(fc, bitmap + extra, ints)
        return Topology(faces, opposite, vertices, fc, a3)
    }

    // ---------------- mesh (nativefree_mesh) ----------------
    private fun reconstructQuantized(faces: IntArray, opposite: IntArray, residuals: ByteArray, channels: Int): IntArray {
        if (residuals.size % (channels * 4) != 0) fail("Invalid mesh residual shape")
        val count = residuals.size / (channels * 4)
        val delta = LongArray(count * channels) { val v = i32(residuals, 4 * it); ((v shr 1) xor -(v and 1)).toLong() }
        val pos = LongArray(count * channels)
        val have = BooleanArray(count)
        val triangles = faces.size / 3
        val seen = BooleanArray(triangles)
        val predictor = LongArray(channels)
        fun assign(v: Int) { for (k in 0 until channels) pos[v * channels + k] = predictor[k] + delta[v * channels + k]; have[v] = true }
        val queue = IntArray(triangles)
        for (t in 0 until triangles) {
            if (seen[t]) continue
            val a = faces[3 * t]; val b = faces[3 * t + 1]; val c = faces[3 * t + 2]
            if (!have[a]) assign(a)
            if (!have[b]) { for (k in 0 until channels) predictor[k] = pos[a * channels + k]; assign(b) }
            if (!have[c]) {
                for (k in 0 until channels) predictor[k] = (pos[a * channels + k] + pos[b * channels + k] + 1) / 2   // signed_half: truncates toward 0
                assign(c)
            }
            var head = 0; var tail = 0
            queue[tail++] = t; seen[t] = true
            while (head < tail) {
                val current = queue[head++]
                for (corner in 3 * current until 3 * current + 3) {
                    val other = opposite[corner]
                    if (other == -1) continue
                    if (other < 0 || other >= faces.size) fail("Mesh adjacency out of range")
                    val vertex = faces[other]
                    if (!have[vertex]) {
                        val pa = faces[nextCorner(corner)]; val pb = faces[prevCorner(corner)]; val pc = faces[corner]
                        for (k in 0 until channels) predictor[k] = pos[pa * channels + k] + pos[pb * channels + k] - pos[pc * channels + k]
                        assign(vertex)
                    }
                    val adj = other / 3
                    if (!seen[adj]) { seen[adj] = true; queue[tail++] = adj }
                }
            }
        }
        if (have.any { !it }) fail("Mesh predictor did not visit every vertex")
        return IntArray(pos.size) { val v = pos[it]; if (v < Int.MIN_VALUE || v > Int.MAX_VALUE) fail("int32 overflow"); v.toInt() }
    }

    /**
     * Pairs each directed edge (vertex -> next) with the earliest still-unpaired reverse edge, exactly like the original
     * HashMap<Long, ArrayDeque<Int>> version (FIFO per edge key, empty lists kept). Profiled on the box 2026-12-02: that
     * map was ~45% of R3D decode CPU - Long keys (a shl 32 or b) hash to a xor b, so an edge and its reverse always share
     * a bucket and the map degraded into tree bins, plus a boxed Long/Int and an ArrayDeque per edge. This uses a
     * primitive open-addressing table (mixed hash) with per-key FIFO linked lists in plain int arrays.
     */
    private fun buildAdjacency(faces: IntArray): IntArray {
        val n = faces.size
        val opposite = IntArray(n) { -1 }
        val cap = Integer.highestOneBit(maxOf(8, n * 2)) shl 1
        val mask = cap - 1
        val keys = LongArray(cap); val used = BooleanArray(cap)
        val head = IntArray(cap); val tail = IntArray(cap)
        val nextInList = IntArray(n)
        fun slotOf(key: Long, create: Boolean): Int {
            var h = key * -0x61c8864680b583ebL; h = h xor (h ushr 29)
            var i = h.toInt() and mask
            while (used[i]) { if (keys[i] == key) return i; i = (i + 1) and mask }
            if (!create) return -1
            used[i] = true; keys[i] = key; head[i] = -1; tail[i] = -1
            return i
        }
        for (corner in 0 until n) {
            val vertex = faces[corner]; val other = faces[nextCorner(corner)]
            val q = slotOf((other.toLong() shl 32) or (vertex.toLong() and 0xffffffffL), false)
            if (q >= 0 && head[q] >= 0) {
                val earlier = head[q]
                head[q] = nextInList[earlier]; if (head[q] < 0) tail[q] = -1
                val a = prevCorner(earlier); val b = prevCorner(corner)
                opposite[a] = b; opposite[b] = a
            } else {
                val s = slotOf((vertex.toLong() shl 32) or (other.toLong() and 0xffffffffL), true)
                nextInList[corner] = -1
                if (tail[s] < 0) head[s] = corner else nextInList[tail[s]] = corner
                tail[s] = corner
            }
        }
        return opposite
    }

    private fun rebuildUvIndices(faces: IntArray, opposite: IntArray, mask: ByteArray, patchMaterials: IntArray, vertices: Int): Pair<IntArray, Int> {
        val triangles = faces.size / 3
        if (mask.size != (triangles + 1) / 2) fail("UV seam mask length mismatch")
        val seen = BooleanArray(triangles)
        val uv = IntArray(faces.size) { -1 }
        var count = 0; var patch = 0
        val adjacency = opposite.copyOf()
        val localStamp = IntArray(vertices) { -1 }; val localIdx = IntArray(vertices)
        val stack = IntArray(triangles)
        for (seed in 0 until triangles) {
            if (seen[seed]) continue
            if (patch >= patchMaterials.size) fail("Not enough UV patch materials")
            if (patchMaterials[patch] != 0) fail("Unsupported mesh material atlas assignment")
            var sp = 0; stack[sp++] = seed; seen[seed] = true
            while (sp > 0) {
                val current = stack[--sp]
                val flags = (u8(mask, current / 2) ushr (current % 2 * 4)) and 15
                for (edge in 0 until 3) {
                    val corner = current * 3 + edge
                    val vertex = faces[corner]
                    if (localStamp[vertex] != patch) { localStamp[vertex] = patch; localIdx[vertex] = count++ }
                    uv[corner] = localIdx[vertex]
                    val other = adjacency[corner]
                    if (other == -1) continue
                    val adj = other / 3
                    if ((flags ushr edge) and 1 == 0 && !seen[adj]) { seen[adj] = true; stack[sp++] = adj }
                    adjacency[corner] = -1; adjacency[other] = -1
                }
            }
            patch++
        }
        if (patch != patchMaterials.size) fail("Unused UV patch materials")
        return uv to count
    }

    class Mesh(val positions: FloatArray, val faces: IntArray, val uv: FloatArray, val uvIndices: IntArray)

    /** Polygon mesh (positions f32 xyz, position-index faces, normalized UV f32, UV-index faces); null = empty mesh. */
    fun decodeMesh(raw: ByteArray, s: Streams = dissect(raw), atlas: ByteArray?): Mesh? {
        val src = raw.sub(s.meshOff, s.meshOff + s.meshLen)
        if (i32(src, 4) != 3) fail("Only TRICO v3 mesh is supported")
        val steps = FloatArray(3) { f32(src, 8 + 4 * it) }
        val topo = decodeTopology(src)
        val (residuals, at0) = readBlock(src, topo.next, topo.vertices, 12)
        var at = at0
        val q = reconstructQuantized(topo.faces, topo.opposite, residuals, 3)
        val positions = FloatArray(q.size) { (q[it].toFloat().toDouble() * steps[0].toDouble()).toFloat() }
        var r = readSigned(src, at); val flagsBits = r[0]; at = r[1].toInt()
        if (flagsBits != 0L) at = readBlock(src, at, ((flagsBits * topo.vertices + 7) / 8).toInt(), 1).second
        r = readSigned(src, at); val hasUv = r[0]; at = r[1].toInt()
        if (topo.faceCount == 0) {
            if (flagsBits != 0L || hasUv != 0L) fail("Unexpected stream in empty polygon mesh")
            return null
        }
        if (hasUv == 0L) fail("TRICO mesh has no UV stream")
        r = readSigned(src, at); val declaredUv = r[0]; at = r[1].toInt()
        val (seams, a1) = readBlock(src, at, (topo.faceCount + 1) / 2, 1)
        r = readSigned(src, a1); val patches = r[0].toInt(); at = r[1].toInt()
        val (rawMaterials, a2) = readBlock(src, at, patches, 4)
        val materials = IntArray(rawMaterials.size / 4) { i32(rawMaterials, 4 * it) }
        val (indices, count) = rebuildUvIndices(topo.faces, topo.opposite, seams, materials, topo.vertices)
        if (count.toLong() != declaredUv) fail("UV count mismatch $count != $declaredUv")
        val adjacency = buildAdjacency(indices)
        val (uvRes, _) = readBlock(src, a2, count, 8)
        val uq = reconstructQuantized(indices, adjacency, uvRes, 2)
        if (atlas == null) fail("Unsupported mesh material atlas assignment")
        val (w, h) = imageDimensions(atlas)
        val rw = (1.0 / w).toFloat().toDouble(); val rh = (1.0 / h).toFloat().toDouble()
        val uv = FloatArray(uq.size) {
            val px = (uq[it].toFloat().toDouble() * steps[1].toDouble()).toFloat()
            (px.toDouble() * (if (it % 2 == 0) rw else rh)).toFloat()
        }
        return Mesh(positions, topo.faces, uv, indices)
    }

    // ---------------- HEIC atlas + georeference (nativefree_extract_heic) ----------------
    private fun isoBox(buf: ByteArray, start: Int): LongArray? {
        if (start + 8 > buf.size) return null
        var size = u32BE(buf, start); var header = 8
        if (size == 1L) {
            if (start + 16 > buf.size) return null
            size = (u32BE(buf, start + 8) shl 32) or u32BE(buf, start + 12); header = 16
        }
        if (size < header || size > buf.size - start) return null
        for (k in 4 until 8) { val v = u8(buf, start + k); if (v < 32 || v > 126) return null }
        return longArrayOf(size, header.toLong())
    }
    private fun u32BE(b: ByteArray, i: Int) = (u8(b, i).toLong() shl 24) or (u8(b, i + 1).toLong() shl 16) or (u8(b, i + 2).toLong() shl 8) or u8(b, i + 3).toLong()
    private fun boxType(b: ByteArray, at: Int) = String(b, at + 4, 4, Charsets.ISO_8859_1)

    /** HEIC payloads embedded in the tile, in file order (byte ranges copied). */
    fun findHeicPayloads(blob: ByteArray): List<ByteArray> {
        val out = ArrayList<ByteArray>()
        val types = setOf("heic", "heix", "hevc", "hevx", "mif1", "msf1")
        var search = 0
        while (true) {
            val mark = indexOf(blob, "ftyp".toByteArray(Charsets.ISO_8859_1), search)
            if (mark < 0) break
            search = mark + 4
            val base = mark - 4
            if (base < 0) continue
            val first = isoBox(blob, base) ?: continue
            if (boxType(blob, base) != "ftyp") continue
            val brands = String(blob, base + 8, (minOf(first[0], 64L).toInt() - 8).coerceAtLeast(0), Charsets.ISO_8859_1)
            if (types.none { brands.contains(it) }) continue
            var pos = base; var endsMdat = false; var hasMeta = false
            for (k in 0 until 24) {
                val item = isoBox(blob, pos) ?: break
                val t = boxType(blob, pos)
                pos += item[0].toInt()
                if (t == "meta") hasMeta = true
                if (t == "mdat") { endsMdat = true; break }
            }
            if (endsMdat && hasMeta) out.add(blob.copyOfRange(base, pos))
        }
        return out
    }
    private fun indexOf(h: ByteArray, n: ByteArray, from: Int): Int {
        outer@ for (i in from..h.size - n.size) { for (j in n.indices) if (h[i + j] != n[j]) continue@outer; return i }
        return -1
    }

    /** Width/height from the single 'ispe' property. */
    fun imageDimensions(image: ByteArray): Pair<Int, Int> {
        val extents = ArrayList<Pair<Int, Int>>()
        fun visit(start: Int, end: Int, depth: Int) {
            if (depth > 8) fail("HEIC metadata nesting exceeds limit")
            var at = start
            while (at < end) {
                val box = isoBox(image, at)
                if (box == null || at + box[0] > end) fail("Invalid HEIC box boundary")
                val size = box[0].toInt()
                val header = if (u8(image, at) == 0 && u8(image, at + 1) == 0 && u8(image, at + 2) == 0 && u8(image, at + 3) == 1) 16 else 8
                val kind = boxType(image, at)
                if (kind == "ispe") {
                    if (size != header + 12) fail("Invalid HEIC ispe property")
                    extents.add(u32BE(image, at + header + 4).toInt() to u32BE(image, at + header + 8).toInt())
                } else if (kind == "meta" || kind == "iprp" || kind == "ipco") {
                    visit(at + header + (if (kind == "meta") 4 else 0), at + size, depth + 1)
                }
                at += size
            }
        }
        visit(0, image.size, 0)
        if (extents.size != 1 || extents[0].first !in 1..32768 || extents[0].second !in 1..32768) fail("Unsupported HEIC spatial extent properties")
        return extents[0]
    }

    /** Georeference: row-major R (9) then ECEF translation (3). */
    fun georeference(blob: ByteArray): DoubleArray {
        if (!isR3d(blob) || blob.size < 180) fail("Not Apple Maps R3D")
        // Apple manifest v1490 (2026-12-02): the byte before this marker went 01 -> 02 (it ends a variable-length
        // header field), so match only the 5 constant bytes. Rotation + translation follow unchanged (box-verified on
        // 9 v1237 + 10 v1490 tiles: same 12 doubles, marker at offset 15 or 16).
        // Markers come from FlyoverRules (box-updatable, default 01 01 00 01 6a); first pattern found wins.
        var start = -1
        for (mark in FlyoverRules.current.georefMarkers) {
            val offset = indexOf(blob, mark, 0)
            if (offset >= 0) { start = offset + mark.size; break }
        }
        if (start < 0) fail("R3D georeference marker not located")
        if (start + 96 > blob.size) fail("Truncated transform")
        val d = DoubleArray(12) { f64(blob, start + 8 * it) }
        if (d.any { !it.isFinite() }) fail("Nonfinite R3D transform")
        val m = d
        val norm = Math.sqrt(m[9] * m[9] + m[10] * m[10] + m[11] * m[11])
        val det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6])
        if (Math.abs(det - 1) > 0.002 || !(norm > 6e6 && norm < 7e6)) fail("R3D transform invalid")
        return d
    }

    /**
     * Per-layer splat shading constants Apple stores inside the splat group (VERIFIED 2026-12-01 against iOS VectorKit
     * 24B156: a Unicorn run of Apple's r3d_world_read_mem on 3 live tiles puts them at world+0x40 / +0x3c8 / +0x3d4; the
     * FlyoverTileData constructor copies them into SplatsMeshInstance; PrepareSplatsSharedArgumentBuffer writes
     * SplatConstants.alphaConcentration = c and SplatConstants.alphaPreFactor = powf(base, c); the tile's lightDir is
     * normalized and specularLight copied as-is).
     * Layout: splat group (top tag 1) field 2 = tag 1, 106 B = 12 f64 georeference, 2 B, f32 c @+98, f32 base @+102;
     * field 3 = tag 4, 24 B = f32x3 lightDir + f32x3 specularLight, both in the tile-local frame of the positions.
     * Observed on every tile so far: c = 1.5, base = 28 (alphaPreFactor 148.16); light varies per tile.
     * Returns [c, base, lx, ly, lz, sr, sg, sb], or null when the container layout differs (the caller logs it).
     */
    fun splatShading(b: ByteArray): FloatArray? {
        if (!isR3d(b)) return null
        val top = tlv(b, 11, b.size)
        if (tags(top) != listOf(1, 2, 3)) return null
        val a = tlv(b, top[0][1] + 1, top[0][1] + top[0][2])
        if (tags(a) != listOf(1, 1, 4, 2, 3) || a[1][2] != 106 || a[2][2] != 24) return null
        val o = a[1][1]; val l = a[2][1]
        return floatArrayOf(f32(b, o + 98), f32(b, o + 102), f32(b, l), f32(b, l + 4), f32(b, l + 8),
            f32(b, l + 12), f32(b, l + 16), f32(b, l + 20))
    }

    // ---------------- style-100 C3MM v2 height index (c3mm_v2_parser.parse, include_cells) ----------------
    /** Occupied z17 cells of a z13 area, packed as (lx shl 16) or (ly shl 8) or h17; checks the index's own tile. */
    fun heightCells(b: ByteArray, z13x: Int, z13y: Int): IntArray {
        if (b.size < 12 || String(b, 0, 4, Charsets.ISO_8859_1) != "C3MM" || u8(b, 4) != 2 || u8(b, 5) != 0) fail("Header")
        val sub = u8(b, 6) or (u8(b, 7) shl 8); val count = i32(b, 8)
        if (sub != 3 || (count != 6 && count != 7)) fail("Section table")
        var pos = 12
        val order = ArrayList<Int>(); val raw = HashMap<Int, ByteArray>()
        for (i in 0 until count) {
            if (b.size - pos < 5) fail("Truncated record")
            val tag = u8(b, pos); val size = i32(b, pos + 1)
            if (size < 5 || size > b.size - pos) fail("Invalid record bounds")
            val end = pos + size
            val payload: ByteArray
            if (tag == 4) {
                if (size != 15) fail("Unknown inline record")
                payload = b.sub(pos + 5, end)
            } else {
                if (size < 23 || u8(b, pos + 5) != 1) fail("Unknown compression method")
                val expected = u32(b, pos + 6)
                if (expected > 100_000_000) fail("Too large")
                val stream = b.sub(pos + 10, end)
                if (!(stream[0] == 0x5d.toByte() && stream[1] == 0.toByte() && stream[2] == 0.toByte() && stream[3] == 0x10.toByte() && stream[4] == 0.toByte())) fail("Unknown LZMA format")
                payload = LZMAInputStream(ByteArrayInputStream(stream)).use { it.readNBytesCompat(expected.toInt()) }
                if (payload.size.toLong() != expected) fail("Wrong decompressed size")
            }
            order.add(tag); raw[tag] = payload; pos = end
        }
        if (pos != b.size) fail("Unexpected trailing data")
        if (order != listOf(0, 8, 9, 1, 5, 6) && order != listOf(4, 0, 8, 9, 1, 5, 6)) fail("Unexpected section order")
        val t8 = raw[8]!!; val t9 = raw[9]!!; val t0 = raw[0]!!; val t5 = raw[5]!!; val t1 = raw[1]!!; val t6 = raw[6]!!
        val n = u8(t8, 0) or (u8(t8, 1) shl 8)
        if (t8.size != 2 + 8 * n) fail("Tag 8 record table mismatch")
        if ((u8(t9, 0) or (u8(t9, 1) shl 8)) != n || t9.size != 2 + 4 * n) fail("Tag 9 record table mismatch")
        if (t0.size != 12 + 4 * n) fail("Tag 0 record table mismatch")
        if (t5.size != 9 + 4 * n) fail("Tag 5 record table mismatch")
        val m = i32(t1, 0)
        if (t6.size != 1 + 2 * (m - n)) fail("Tag 6 count mismatch")
        val zoomHi = u8(t0, 0); val south = u32(t0, 1); val east = u32(t0, 5); val zoomLo = u8(t0, 9); val c16 = u8(t0, 10) or (u8(t0, 11) shl 8)
        if (!(zoomHi in 4..30 && zoomLo == zoomHi + 3 && east % 16 == 0L && south % 16 == 0L && c16 == n)) fail("Invalid coordinate index header")
        val xx = east / 16; val yy = ((1L shl zoomHi) - south) / 16 - 1; val zz = zoomHi - 4
        if (zz != 13 || xx != z13x.toLong() || yy != z13y.toLong()) fail("Height index coordinates do not match request")
        val cells = HashSet<Int>()
        for (k in 0 until n) {
            val v = i32(t0, 12 + 4 * k)
            cells.add((((v ushr 8) and 15) shl 16) or (((v ushr 20) and 15) shl 8) or (v and 255))
        }
        if (cells.size != n) fail("Duplicate indexed tile")
        return cells.toIntArray()
    }
    private fun java.io.InputStream.readNBytesCompat(n: Int): ByteArray {
        val out = ByteArray(n); var off = 0
        while (off < n) { val r = read(out, off, n - off); if (r < 0) break; off += r }
        return if (off == n) out else out.copyOf(off)
    }
}
