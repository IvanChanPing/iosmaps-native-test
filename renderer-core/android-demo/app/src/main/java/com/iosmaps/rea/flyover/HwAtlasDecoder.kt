package com.iosmaps.rea.flyover

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * HwAtlasDecoder — Android's equivalent of iOS's CMPhoto hardware decode for the Flyover mesh atlases
 * (research RE-006: iOS VectorKit decodes them with CMPhoto into an IOSurface, YUV 420f / BGRA, zero CPU copy).
 *
 * WHY: BitmapFactory / ImageDecoder decode HEIC through StagefrightMetadataRetriever, which asks for SOFTWARE codecs first
 * (`flags = preferhw ? 0 : MediaCodecList::kPreferSoftwareCodecs`, prop media.stagefright.thumbnail.prefer_hw_codecs, default
 * false; AOSP main, read 2026-12-02) and then converts YUV->RGB on the CPU (ColorConverter). Phone logs: heicMs p50 ~344 ms.
 *
 * HOW (hardware forced by choosing the codec ourselves):
 *  1. [parse]: the atlas is a single-item HEIF (box-checked 2026-12-02: one hvc1 item, 8-bit 4:2:0, 4-byte NAL lengths,
 *     no colr box). hvcC VPS/SPS/PPS -> Annex-B (csd-0); the item's bytes (iloc, construction 0) -> Annex-B frame.
 *  2. [decode]: HEVC decoder picked from MediaCodecList: API 29+ isHardwareAccelerated && !isSoftwareOnly, older: not the
 *     platform software ones (OMX.google.*, c2.android.*). MediaCodec.createByCodecName -> one frame -> YUV_420_888 Image.
 *  3. Output kept as YUV (tight Y plane + interleaved UV plane) for GL R8 + RG8 textures; the mesh shader converts to RGB,
 *     so GPU memory is ~1.5 B/px (+mips) instead of 4, with the same decoded pixels (HEVC decoding is bit-exact).
 *  Colour: range + standard come from the decoder's output format, mapped like AOSP ColorConverter::getMatrix
 *  (unspecified 8-bit -> BT.601; full range only when the decoder says COLOR_RANGE_FULL), i.e. what BitmapFactory shows today.
 * POOL (user 2026-12-02, phone log 14:36: one shared decoder = 128 ms/atlas but tiles waited 0.65 s in line for it):
 * up to `want` instances (live HW_DECODERS, capped by the codec's maxSupportedInstances), each kept open between images
 * and reconfigured only when the atlas size changes. Yuv.waitMs = time waiting for a free instance, openMs = create/
 * configure (or flush) time, so the log shows what each image really cost.
 * Any problem -> null + [lastFailure]; the caller falls back to BitmapFactory and logs why.
 */
/** Purpose: reuse the existing full-resolution hardware atlas BUFFER decoder in the native test module.
 * Invocation: LiveFlyover workers; native renderer consumes tight planes with complete mip chains.
 * Contract: the adaptive Surface implementation is intentionally absent; decoder selection, HEIF parsing,
 * crop/stride copying, pooling and color matrices reuse the inspected existing owner. Null/error keeps RGBA fallback.
 * Verification: real HEIF/Annex-B fixture parity and native GL color/mip checks; phone performance pending. */
object HwAtlasDecoder {
    @Volatile var adaptive: Boolean? = null; private set
    class Hevc(val w: Int, val h: Int, val csd: ByteArray, val frame: ByteArray)
    /** y: w*h bytes; uv: cw*ch*2 bytes (U,V interleaved), cw = (w+1)/2, ch = (h+1)/2. standard: MediaFormat.COLOR_STANDARD_*. */
    class Yuv(val w: Int, val h: Int, val y: ByteBuffer, val uv: ByteBuffer, val fullRange: Boolean, val standard: Int,
              val codec: String, val ms: Double) { var waitMs = 0.0; var openMs = 0.0; var copyMs = 0.0 }

    @Volatile var lastFailure: String? = null
    /** Plane layout of the first decoded image (strides/crop), logged once so the copy path is visible. */
    @Volatile var layout: String = ""
    /** One hardware decoder instance: its own MediaCodec, configured for one atlas size. */
    private class Inst { var codec: MediaCodec? = null; var w = 0; var h = 0 }
    private val idle = java.util.concurrent.LinkedBlockingDeque<Inst>()   // oldest-used first (LRU)
    private val poolLock = Any()
    private var made = 0
    // KEEP-ALIVE POOL (user 2026-12-02 "can it just stay on"): MediaCodec docs (read 2026-12-02): when decoding to
    // buffers (no Surface) adaptive playback is off and a size change needs stop-configure-start; flush() does not
    // support format discontinuities. Phone log 19:23: >12 atlas sizes (960..1376), set-up 80-140 ms vs 7-12 ms for a
    // same-size flush. So idle decoders stay configured for their size (up to live HW_POOL_MAX, LRU), and only HW_DECODERS
    // of them decode at once. Counters show how often a ready decoder was found.
    private val gate = java.util.concurrent.locks.ReentrantLock(); private val gateFree = gate.newCondition()
    private var active = 0
    @Volatile var sizeHits = 0; private set
    @Volatile var reconfigs = 0; private set
    @Volatile var created = 0; private set
    /** Instances created so far / the codec's own limit (MediaCodecInfo.CodecCapabilities.getMaxSupportedInstances). */
    @Volatile var poolSize = 0; private set
    @Volatile var maxInstances = 0; private set
    /** Waits until fewer than `want` decoders are busy; then an idle one already set up for this size, else a new one
     *  (up to `poolMax` alive), else the least-recently-used idle one (it is reconfigured for this size). */
    private fun take(want: Int, poolMax: Int, w: Int, h: Int): Inst {
        gate.lock()
        try {
            while (active >= want) gateFree.await()
            active++
            idle.firstOrNull { it.w == w && it.h == h && it.codec != null }?.let { if (idle.remove(it)) { sizeHits++; return it } }
            if (made < maxOf(poolMax, want)) { made++; poolSize = made; return Inst() }
            idle.pollFirst()?.let { return it }
            made++; poolSize = made; return Inst()
        } finally { gate.unlock() }
    }
    private fun release(inst: Inst) {
        gate.lock(); try { idle.addLast(inst); active--; gateFree.signal() } finally { gate.unlock() }
    }
    /** App hidden / memory pressure: free every idle decoder (they are recreated on demand). Returns how many. */
    fun trimIdle(): Int {
        gate.lock()
        try {
            var n = 0
            for (i in idle) i.codec?.let { runCatching { it.stop() }; runCatching { it.release() }; i.codec = null; i.w = 0; i.h = 0; n++ }
            return n
        } finally { gate.unlock() }
    }
    private var hwName: String? = null; private var searched = false
    /** One-line description of the HEVC decoders found (logged once by the caller). */
    @Volatile var decoders: String = ""

    // ---------------- HEIF -> Annex-B (pure JVM, unit-tested on the box) ----------------
    private fun u16(b: ByteArray, o: Int) = ((b[o].toInt() and 255) shl 8) or (b[o + 1].toInt() and 255)
    private fun u32(b: ByteArray, o: Int) = (u16(b, o).toLong() shl 16) or u16(b, o + 2).toLong()
    private fun uN(b: ByteArray, o: Int, n: Int): Long { var v = 0L; for (i in 0 until n) v = (v shl 8) or (b[o + i].toLong() and 255); return v }
    private fun type(b: ByteArray, o: Int) = String(b, o + 4, 4, Charsets.ISO_8859_1)

    fun parse(b: ByteArray): Hevc? {
        var hvcC = -1; var hvcCEnd = -1; var ispe = -1; var iloc = -1; var ilocEnd = -1; var items = 0
        fun walk(start: Int, end: Int) {
            var o = start
            while (o + 8 <= end) {
                var size = u32(b, o); var hdr = 8
                if (size == 1L) { size = uN(b, o + 8, 8); hdr = 16 } else if (size == 0L) size = (end - o).toLong()
                if (size < hdr || o + size > end) return
                val e = (o + size).toInt()
                when (type(b, o)) {
                    "meta" -> walk(o + hdr + 4, e)
                    "iprp", "ipco" -> walk(o + hdr, e)
                    "hvcC" -> { items++; hvcC = o + hdr; hvcCEnd = e }
                    "ispe" -> ispe = o + hdr + 4
                    "iloc" -> { iloc = o + hdr; ilocEnd = e }
                }
                o = e
            }
        }
        walk(0, b.size)
        if (items != 1 || hvcC < 0 || ispe < 0 || iloc < 0) { lastFailure = "heif: hvcC=$items ispe=${ispe >= 0} iloc=${iloc >= 0}"; return null }
        val w = u32(b, ispe).toInt(); val h = u32(b, ispe + 4).toInt()
        // hvcC (ISO/IEC 14496-15): 22 fixed bytes, lengthSizeMinusOne in byte 21 low bits, then arrays of NAL units.
        val lenSize = (b[hvcC + 21].toInt() and 3) + 1
        var p = hvcC + 23; val csd = java.io.ByteArrayOutputStream()
        repeat(b[hvcC + 22].toInt() and 255) {
            val n = u16(b, p + 1); p += 3
            repeat(n) { val l = u16(b, p); csd.write(START); csd.write(b, p + 2, l); p += 2 + l }
        }
        if (p > hvcCEnd) { lastFailure = "heif: hvcC overrun"; return null }
        // iloc (ISO/IEC 14496-12 8.11.3), versions 0..2, one item, one extent, construction method 0 (file offset).
        val ver = b[iloc].toInt() and 255; var q = iloc + 4
        val offSz = (b[q].toInt() ushr 4) and 15; val lenSz = b[q].toInt() and 15
        val baseSz = (b[q + 1].toInt() ushr 4) and 15; val idxSz = if (ver >= 1) b[q + 1].toInt() and 15 else 0; q += 2
        val count = if (ver < 2) u16(b, q).also { q += 2 } else u32(b, q).toInt().also { q += 4 }
        if (count != 1) { lastFailure = "heif: iloc items=$count"; return null }
        q += if (ver < 2) 2 else 4
        if (ver >= 1) { if ((u16(b, q) and 15) != 0) { lastFailure = "heif: construction method"; return null }; q += 2 }
        q += 2
        val base = uN(b, q, baseSz); q += baseSz
        if (u16(b, q) != 1) { lastFailure = "heif: extents=${u16(b, q)}"; return null }; q += 2
        q += idxSz
        val off = (base + uN(b, q, offSz)).toInt(); q += offSz; val len = uN(b, q, lenSz).toInt(); q += lenSz
        if (q > ilocEnd || off < 0 || len <= 0 || off + len > b.size) { lastFailure = "heif: extent $off+$len of ${b.size}"; return null }
        val frame = java.io.ByteArrayOutputStream(len + 64); var k = off
        while (k + lenSize <= off + len) {
            val n = uN(b, k, lenSize).toInt(); k += lenSize
            if (n <= 0 || k + n > off + len) { lastFailure = "heif: NAL length $n"; return null }
            frame.write(START); frame.write(b, k, n); k += n
        }
        return Hevc(w, h, csd.toByteArray(), frame.toByteArray())
    }

    // ---------------- hardware decode (Android) ----------------
    private fun hardwareDecoder(): String? {
        if (searched) return hwName
        searched = true
        val all = ArrayList<String>()
        for (i in MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos) {
            if (i.isEncoder || i.supportedTypes.none { it.equals(MIME, ignoreCase = true) }) continue
            val hw = if (Build.VERSION.SDK_INT >= 29) i.isHardwareAccelerated && !i.isSoftwareOnly
                     else !(i.name.startsWith("OMX.google.") || i.name.startsWith("c2.android."))
            all.add(i.name + if (hw) "(hw)" else "(sw)")
            if (hw && hwName == null) {
                hwName = i.name
                val caps = runCatching { i.getCapabilitiesForType(i.supportedTypes.first { it.equals(MIME, ignoreCase = true) }) }.getOrNull()
                maxInstances = caps?.maxSupportedInstances ?: 0
                adaptive = caps?.isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_AdaptivePlayback) == true
            }
        }
        decoders = all.joinToString(",")
        return hwName
    }

    fun decode(heif: ByteArray, want: Int = 1, copyMode: Int = 1, poolMax: Int = want, surface: Boolean = false, surfaceMax: Int = 2048): Yuv? {
        val t0 = System.nanoTime()
        val s = parse(heif) ?: return null
        val name = synchronized(poolLock) { hardwareDecoder() } ?: run { lastFailure = "no hardware HEVC decoder [$decoders]"; return null }
        val cap = if (maxInstances > 0) maxInstances else 16
        val inst = take(want.coerceIn(1, cap), poolMax.coerceIn(1, cap), s.w, s.h)
        val tGot = System.nanoTime()
        try {
            var c = inst.codec
            if (c == null || inst.w != s.w || inst.h != s.h) {
                if (c == null) created++ else reconfigs++
                c?.let { runCatching { it.stop() }; runCatching { it.release() } }
                inst.codec = null; inst.w = 0; inst.h = 0
                c = MediaCodec.createByCodecName(name)
                val f = MediaFormat.createVideoFormat(MIME, s.w, s.h)
                f.setByteBuffer("csd-0", ByteBuffer.wrap(s.csd))
                f.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible)
                c.configure(f, null, null, 0); c.start()
                inst.codec = c; inst.w = s.w; inst.h = s.h
            } else c.flush()                       // previous image ended with EOS; flush returns the codec to Running
            val tOpen = System.nanoTime()
            // Parameter sets are also sent in-band, so a different SPS/PPS at the same size still decodes after flush.
            val input = s.csd + s.frame
            val info = MediaCodec.BufferInfo(); val deadline = tOpen + TIMEOUT_NS
            var queued = false; var eos = false; var out: Yuv? = null
            while (out == null) {
                if (System.nanoTime() > deadline) throw IllegalStateException("timeout ${TIMEOUT_NS / 1_000_000} ms")
                if (!eos) {
                    val ii = c.dequeueInputBuffer(2_000)
                    if (ii >= 0) {
                        val buf = c.getInputBuffer(ii)!!; buf.clear()
                        if (!queued) {
                            if (buf.capacity() < input.size) throw IllegalStateException("input ${input.size} B > buffer ${buf.capacity()} B")
                            buf.put(input); c.queueInputBuffer(ii, 0, input.size, 0, 0); queued = true
                        } else { c.queueInputBuffer(ii, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM); eos = true }
                    }
                }
                val oi = c.dequeueOutputBuffer(info, 2_000)
                if (oi >= 0) {
                    val img = if (info.size > 0) c.getOutputImage(oi) else null
                    if (img != null) {
                        try { out = copy(img, c.outputFormat, name, t0, copyMode) } finally { img!!.close() }
                    }
                    c.releaseOutputBuffer(oi, false)
                    if (out == null && (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) throw IllegalStateException("end of stream without a frame")
                }
            }
            check(out!!.w == s.w && out.h == s.h) { "decoded crop differs from HEIF dimensions" }
            out.waitMs = (tGot - t0) / 1e6; out.openMs = (tOpen - tGot) / 1e6
            return out
        } catch (e: Throwable) {
            lastFailure = "$name: ${e.javaClass.simpleName}: ${e.message}"
            inst.codec?.let { runCatching { it.release() } }; inst.codec = null; inst.w = 0; inst.h = 0
            return null
        } finally { release(inst) }
    }

    /**
     * YUV_420_888 Image -> tight Y + interleaved UV (crop rect respected; any row/pixel stride).
     * copyMode (live HW_COPY_MODE, user 2026-12-02 "quick fix ... switch between them live"):
     *  0 = original per-byte path (one ByteBuffer.get + put per chroma byte, ~1.5 M calls for a 2048x2048 atlas);
     *  1 = bulk: the whole Y plane in one copy when it is tightly packed, else one bulk read per row; chroma rows are bulk
     *      read into arrays and interleaved in a plain array loop. Same bytes out as mode 0 (same reads, same order).
     * The zero-copy route (decoder output straight into a GPU texture, the iOS IOSurface way) is NOT here: an external
     * texture cannot have mipmaps, which would make distant buildings shimmer (a quality loss); the overlay logs the GL
     * extensions it would need so that route can be judged from data.
     */
    private fun copy(img: android.media.Image, fmt: MediaFormat, name: String, t0: Long, copyMode: Int): Yuv {
        val tc = System.nanoTime()
        val crop = img.cropRect; val w = crop.width(); val h = crop.height()
        val cw2 = (w + 1) / 2; val ch2 = (h + 1) / 2
        val y = ByteBuffer.allocateDirect(w * h).order(ByteOrder.nativeOrder())
        val pY = img.planes[0]; val yb = pY.buffer; val row = ByteArray(w)
        val pU = img.planes[1]; val pV = img.planes[2]; val ub = pU.buffer; val vb = pV.buffer
        if (layout.isEmpty()) layout = "fmt=${img.format} img=${img.width}x${img.height} crop=${crop.left},${crop.top},${w}x$h " +
            "Y:ps${pY.pixelStride}/rs${pY.rowStride} U:ps${pU.pixelStride}/rs${pU.rowStride} V:ps${pV.pixelStride}/rs${pV.rowStride}"
        if (copyMode >= 1 && pY.pixelStride == 1 && pY.rowStride == w && crop.left == 0 && yb.capacity() >= (crop.top + h) * w) {
            val d = yb.duplicate(); val s = crop.top * w; d.limit(s + w * h); d.position(s); y.put(d)
        } else for (r in 0 until h) {
            val base = (crop.top + r) * pY.rowStride + crop.left * pY.pixelStride
            if (pY.pixelStride == 1) { yb.position(base); yb.get(row, 0, w); y.put(row) }
            else for (x in 0 until w) y.put(yb.get(base + x * pY.pixelStride))
        }
        val uv = ByteBuffer.allocateDirect(cw2 * ch2 * 2).order(ByteOrder.nativeOrder())
        if (copyMode >= 1) {
            val psU = pU.pixelStride; val psV = pV.pixelStride
            val lenU = (cw2 - 1) * psU + 1; val lenV = (cw2 - 1) * psV + 1
            val uRow = ByteArray(lenU); val vRow = ByteArray(lenV); val out = ByteArray(cw2 * 2)
            val ud = ub.duplicate(); val vd = vb.duplicate()
            for (r in 0 until ch2) {
                ud.position((crop.top / 2 + r) * pU.rowStride + (crop.left / 2) * psU); ud.get(uRow, 0, lenU)
                vd.position((crop.top / 2 + r) * pV.rowStride + (crop.left / 2) * psV); vd.get(vRow, 0, lenV)
                var o = 0
                for (x in 0 until cw2) { out[o] = uRow[x * psU]; out[o + 1] = vRow[x * psV]; o += 2 }
                uv.put(out, 0, o)
            }
        } else for (r in 0 until ch2) {
            val ur = (crop.top / 2 + r) * pU.rowStride + (crop.left / 2) * pU.pixelStride
            val vr = (crop.top / 2 + r) * pV.rowStride + (crop.left / 2) * pV.pixelStride
            for (x in 0 until cw2) { uv.put(ub.get(ur + x * pU.pixelStride)); uv.put(vb.get(vr + x * pV.pixelStride)) }
        }
        y.position(0); uv.position(0)
        val range = if (fmt.containsKey(MediaFormat.KEY_COLOR_RANGE)) fmt.getInteger(MediaFormat.KEY_COLOR_RANGE) else 0
        val std = if (fmt.containsKey(MediaFormat.KEY_COLOR_STANDARD)) fmt.getInteger(MediaFormat.KEY_COLOR_STANDARD) else 0
        return Yuv(w, h, y, uv, range == MediaFormat.COLOR_RANGE_FULL, std, name, (System.nanoTime() - t0) / 1e6)
            .also { it.copyMs = (System.nanoTime() - tc) / 1e6 }
    }

    /**
     * Column-major mat3 for GLSL (rgb = M * vec3(Y', U-0.5, V-0.5)) and (yOffset, yScale), mirroring AOSP
     * ColorConverter::getMatrix: BT.709 for COLOR_STANDARD_BT709, BT.2020 for BT2020, otherwise BT.601 (8-bit default);
     * limited range expands Y by 255/219 after -16/255 and chroma by 255/224.
     */
    fun matrix(fullRange: Boolean, standard: Int): Pair<FloatArray, FloatArray> {
        val (kr, kb) = when (standard) {
            MediaFormat.COLOR_STANDARD_BT709 -> 0.2126 to 0.0722
            MediaFormat.COLOR_STANDARD_BT2020 -> 0.2627 to 0.0593
            else -> 0.299 to 0.114
        }
        val kg = 1 - kr - kb; val s = if (fullRange) 1.0 else 255.0 / 224.0
        val rv = 2 * (1 - kr) * s; val bu = 2 * (1 - kb) * s
        val gu = 2 * kb * (1 - kb) / kg * s; val gv = 2 * kr * (1 - kr) / kg * s
        val m = floatArrayOf(1f, 1f, 1f, 0f, (-gu).toFloat(), bu.toFloat(), rv.toFloat(), (-gv).toFloat(), 0f)
        val yv = if (fullRange) floatArrayOf(0f, 1f) else floatArrayOf(16f / 255f, 255f / 219f)
        return m to yv
    }

    private const val MIME = "video/hevc"
    private const val TIMEOUT_NS = 1_000_000_000L
    private val START = byteArrayOf(0, 0, 0, 1)
}
