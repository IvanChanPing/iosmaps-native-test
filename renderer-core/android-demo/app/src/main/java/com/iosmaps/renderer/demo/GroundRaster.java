package com.iosmaps.renderer.demo;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;

/** iOS ground material raster of one style-58 tile ("3D ground colours", Claude 2026-12-07).
 *
 * What: the per-pixel material map Apple ships in VMP4 chapter 155. Each pixel names a material STACK; each stack lists
 * DvMt ground materials (style-60 assets: grass, paving, plain ground ...).
 * Why: in Apple's detailed-map (Kittyhawk) regions iOS hides flat park/cemetery fills (attr 184 = InKittyhawkRegion) and
 * colours the 3D ground (PINETerrain) per pixel from this raster instead (VectorKit md::MaterialRaster
 * ::updateStyleTextureIfNecessary 0x1b64d36bc + Metal DaVinci::ground_fragment). Without it those areas draw white.
 * How it fits: tile_wire.cpp writes NXYP/12 -> NativeMapGeometry.read -> withSurface carries it from the style-58 tile ->
 * NativeGpuRenderer uploads {@link #chapter} via native addGround (decoded to a GL_R8 texture natively, so the 1 MB
 * index image never lives in the Java heap) and colours PINETerrain with {@link GroundStyle} stack colours.
 * Contract: immutable after construction; ids/stacks bounded on read; EMPTY when the tile has no chapter 155.
 * Verification: host wire read of real tiles (/tmp/cem); device rendering UNVERIFIED. */
final class GroundRaster {
    static final GroundRaster EMPTY = new GroundRaster(0, 0, new long[0], new short[0][], new byte[0], "");
    final int width, height;
    final long[] materialIds;     // DvMt material keys (style-60 assets)
    final short[][] stacks;       // per raster value: indices into materialIds, source order (iOS sorts by zIndex)
    final byte[] chapter;         // decoded chapter-155 bytes, re-decoded natively at GPU upload
    final String error;           // non-empty when the native decode failed (NXYP/12 status 2)
    // Which part of the raster this tile covers (user 2026-12-07: "I want ones like that to be green"). Apple ships
    // chapter 155 only at z14/z15 (Queens cemetery probe); z16/z17 style-58 tiles colour PINETerrain with one flat direct
    // material, so iOS itself turns those areas beige when zooming in. Deliberate test-app choice (NOT iOS behaviour):
    // a tile without its own raster borrows the nearest ancestor's (NativeTileClient), covering cell (col,row) of a
    // span x span grid, rows counted from the north like tile y. span 1 = the tile's own raster.
    final int span, col, row;

    private GroundRaster(int width, int height, long[] materialIds, short[][] stacks, byte[] chapter, String error) {
        this(width, height, materialIds, stacks, chapter, error, 1, 0, 0);
    }
    private GroundRaster(int width, int height, long[] materialIds, short[][] stacks, byte[] chapter, String error,
                         int span, int col, int row) {
        this.width = width; this.height = height; this.materialIds = materialIds; this.stacks = stacks;
        this.chapter = chapter; this.error = error; this.span = span; this.col = col; this.row = row;
    }

    /** This ancestor raster as seen from a descendant tile at cell (col,row) of a span x span grid. */
    GroundRaster inAncestor(int span, int col, int row) {
        if (span < 1 || col < 0 || row < 0 || col >= span || row >= span) throw new IllegalArgumentException("Bad ground cell");
        return new GroundRaster(width, height, materialIds, stacks, chapter, error, span, col, row);
    }

    boolean present() { return chapter.length > 0 && stacks.length > 0; }

    /** NXYP/12 trailer (tile_wire.cpp): u32 status 0 none / 1 ok / 2 error, then the ok or error body. */
    static GroundRaster readWire(DataInputStream in) throws IOException {
        int status = in.readInt();
        if (status == 0) return EMPTY;
        if (status == 2) {
            int n = in.readInt();
            if (n < 0 || n > 4096) throw new IOException("Bad ground raster error size");
            byte[] text = new byte[n]; in.readFully(text);
            return new GroundRaster(0, 0, new long[0], new short[0][], new byte[0],
                    new String(text, java.nio.charset.StandardCharsets.UTF_8));
        }
        if (status != 1) throw new IOException("Bad ground raster status");
        return readBody(in);
    }

    private static GroundRaster readBody(DataInputStream in) throws IOException {
        int width = in.readInt(), height = in.readInt();
        if (width < 1 || height < 1 || width > 4096 || height > 4096) throw new IOException("Bad ground raster size");
        int ids = in.readInt();
        if (ids < 1 || ids > 4096) throw new IOException("Bad ground material count");
        long[] materialIds = new long[ids];
        for (int i = 0; i < ids; i++) materialIds[i] = (long) in.readInt() << 32 | (in.readInt() & 0xffffffffL);
        int count = in.readInt();
        if (count < 1 || count > 256) throw new IOException("Bad ground stack count");
        short[][] stacks = new short[count][];
        for (int s = 0; s < count; s++) {
            int n = in.readInt();
            if (n < 0 || n > 64) throw new IOException("Bad ground stack size");
            stacks[s] = new short[n];
            for (int k = 0; k < n; k++) {
                int index = in.readInt();
                if (index < 0 || index >= ids) throw new IOException("Bad ground stack material");
                stacks[s][k] = (short) index;
            }
        }
        int bytes = in.readInt();
        if (bytes < 1 || bytes > (1 << 20)) throw new IOException("Bad ground chapter size");
        byte[] chapter = new byte[bytes]; in.readFully(chapter);
        return new GroundRaster(width, height, materialIds, stacks, chapter, "");
    }

    /** Decoded-tile cache (NativeMapGeometry CACHE_FORMAT 21): wire body + span/col/row, errors cached as absent. */
    void writeCache(DataOutputStream out) throws IOException {
        if (!present()) { out.writeInt(0); return; }
        out.writeInt(1);
        out.writeInt(width); out.writeInt(height);
        out.writeInt(materialIds.length);
        for (long id : materialIds) { out.writeInt((int) (id >>> 32)); out.writeInt((int) id); }
        out.writeInt(stacks.length);
        for (short[] stack : stacks) { out.writeInt(stack.length); for (short k : stack) out.writeInt(k); }
        out.writeInt(chapter.length); out.write(chapter);
        out.writeInt(span); out.writeInt(col); out.writeInt(row);
    }

    static GroundRaster readCache(DataInputStream in) throws IOException {
        int status = in.readInt();
        if (status == 0) return EMPTY;
        if (status != 1) throw new IOException("Bad cached ground raster");
        GroundRaster body = readBody(in);
        int span = in.readInt(), col = in.readInt(), row = in.readInt();
        if (span < 1 || span > 8 || col < 0 || row < 0 || col >= span || row >= span) throw new IOException("Bad cached ground cell");
        return span == 1 ? body : body.inAncestor(span, col, row);
    }
}
