package com.iosmaps.renderer.demo;

/** Purpose: keep built flat-map building fills/outlines on disk so a tile reloaded from the decoded cache (or after
 * an app restart) gets its buildings without rebuilding them.
 * Why (phone log 2026-12-04, build a4a23b1): every disk-cache tile still rebuilt its outlines (BuildingFootprints.fromMesh,
 * up to 228 ms per tile on 2 threads) and in Map mode the tile waits for them (held up to 45 tiles per second).
 * Reading the saved packed arrays back is a plain file read.
 * Key: the tile's own building mesh (length + CRC32 + Adler32 in the file name), so a changed tile can never pick up an
 * old footprint, and no tileset version is needed. FORMAT is in the header; bump it when BuildingFootprints changes.
 * Invocation: NativeMapGeometry's footprint thread only (never UI/GL). Contract: any read problem deletes the file and
 * returns null (caller builds); save failures are ignored (next run builds again). Oldest-first trim to BUDGET.
 * Byte order: packed arrays are in the device's native order; the header records it and a mismatch is a miss.
 */
final class FootprintDiskCache {
    private static final int MAGIC = 0x4e4d4631, FORMAT = 1;
    private static final long BUDGET = 256L << 20;
    static volatile java.io.File dir;   // set by NativeTileClient.setDiskCache
    static volatile int diagHits, diagMisses; static volatile long diagReadNanosMax;
    private static final java.util.concurrent.atomic.AtomicInteger writes = new java.util.concurrent.atomic.AtomicInteger();

    private FootprintDiskCache() {}

    /** Saved footprints for this mesh, or else freshly built ones (then saved). */
    static BuildingFootprints load(byte[] mesh) {
        java.io.File folder = dir;
        java.io.File file = folder == null ? null : new java.io.File(folder, name(mesh));
        if (file != null && file.isFile()) {
            long started = System.nanoTime();
            BuildingFootprints saved = read(file, mesh.length);
            if (saved != null) {
                long nanos = System.nanoTime() - started;
                diagHits++; if (nanos > diagReadNanosMax) diagReadNanosMax = nanos;
                file.setLastModified(System.currentTimeMillis());
                return saved;
            }
            file.delete();
        }
        diagMisses++;
        BuildingFootprints built = BuildingFootprints.fromMesh(mesh);
        if (file != null) write(file, built, mesh.length);
        return built;
    }

    static String name(byte[] mesh) {
        java.util.zip.CRC32 crc = new java.util.zip.CRC32(); crc.update(mesh);
        java.util.zip.Adler32 adler = new java.util.zip.Adler32(); adler.update(mesh);
        return mesh.length + "_" + Long.toHexString(crc.getValue()) + "_" + Long.toHexString(adler.getValue()) + ".nmf";
    }

    private static BuildingFootprints read(java.io.File file, int meshLength) {
        try (java.io.DataInputStream in = new java.io.DataInputStream(new java.io.BufferedInputStream(
                new java.io.FileInputStream(file), 1 << 16))) {
            if (in.readInt() != MAGIC || in.readInt() != FORMAT || in.readInt() != meshLength
                    || in.readBoolean() != (java.nio.ByteOrder.nativeOrder() == java.nio.ByteOrder.LITTLE_ENDIAN)) return null;
            BuildingFootprints f = BuildingFootprints.empty();
            f.fill.readPacked(in); f.outline.readPacked(in);
            return f;
        } catch (java.io.IOException | RuntimeException bad) {
            return null;
        }
    }

    private static void write(java.io.File file, BuildingFootprints f, int meshLength) {
        java.io.File temp = new java.io.File(file.getPath() + "." + Thread.currentThread().getId() + ".tmp");
        try (java.io.DataOutputStream out = new java.io.DataOutputStream(new java.io.BufferedOutputStream(
                new java.io.FileOutputStream(temp), 1 << 16))) {
            out.writeInt(MAGIC); out.writeInt(FORMAT); out.writeInt(meshLength);
            out.writeBoolean(java.nio.ByteOrder.nativeOrder() == java.nio.ByteOrder.LITTLE_ENDIAN);
            f.fill.writePacked(out); f.outline.writePacked(out);
        } catch (java.io.IOException | RuntimeException failed) { temp.delete(); return; }
        if (!temp.renameTo(file)) { temp.delete(); return; }
        if (writes.incrementAndGet() % 32 == 0) trim(file.getParentFile());
    }

    private static synchronized void trim(java.io.File folder) {
        java.io.File[] files = folder.listFiles((d, n) -> n.endsWith(".nmf"));
        if (files == null) return;
        long total = 0;
        for (java.io.File f : files) total += f.length();
        if (total <= BUDGET) return;
        java.util.Arrays.sort(files, java.util.Comparator.comparingLong(java.io.File::lastModified));
        for (java.io.File f : files) {
            if (total <= BUDGET * 3 / 4) break;
            long size = f.length();
            if (f.delete()) total -= size;
        }
    }
}
