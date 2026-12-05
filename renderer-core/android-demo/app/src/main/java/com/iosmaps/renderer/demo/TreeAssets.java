package com.iosmaps.renderer.demo;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.net.URL;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.Base64;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import javax.crypto.Cipher;
import javax.crypto.spec.IvParameterSpec;
import javax.crypto.spec.SecretKeySpec;

/**
 * Purpose: iOS 3D tree models + colours for the native test app's 3D mode (Claude 2026-12-04).
 * Source (VERIFIED on the box 2026-12-04, see claude-review/rea-trees/TREES_JOURNAL.md):
 * - tile instances name a DVas model (asset kind 8, style-59 asset tileset) and a material map; the model binds each
 *   part (canopy, trunk) of that map to a DvMt material (style-60 asset tileset);
 * - assets: GET https://gspe19-ssl.ls.apple.com/asset/v3/{model|material}/{u64}/{tileset version}?style={59|60}&amp;preflight=2,
 *   signed like the Flyover requests (sid = 40 random digits inside the signed text), gzip body;
 * - DvMt grammar from VectorKit MaterialSheet::decodeMaterial / decodeProperty (Codex parse of both tree materials
 *   consumes every byte). Sheet property key 8 kind 0 is the base RGBA (foliage #d0dea6, trunk #dfc6be).
 * NOT verified: which DvMt material variant iOS picks by day (selected by style attributes). Default = sheet base
 * colour; live key TESTAPP_TREE_MATERIAL_VARIANT (index, -1 = sheet) picks a variant, TESTAPP_TREE_COLOUR_ZOOM picks
 * the zoom range of a ranged colour. Lighting in the shader is ours.
 * Textures (Claude 2026-12-04): each DvMt ends with a texture table (u32 flags, u8 format, u8 tag, varint length, payload;
 * VectorKit MaterialSheet::decodeMaterial, Codex inspect_materials.py consumed all 105 surveyed materials to the last
 * byte). Format 1 = an .astc file (all surveyed: 8x8 blocks, square 128..1024). Texture 0 is used (statue host render:
 * texture 0 + UVs = green statue, gold flame, beige pedestal); what texture 1 is for is NOT known. atlas() stacks the
 * mesh's material textures vertically into one ASTC 8x8 file (block rows concatenate; narrower images pad each row with
 * their last block) and returns per-material rects for buildMesh. Live key TESTAPP_TREE_TEXTURES (1 on, 0 off) in
 * NativeGpuRenderer switches sampling off without a rebuild.
 * Invocation: NativeTileClient publishes the manifest token + style 59/60 versions; NativeGpuRenderer asks mesh() on
 * the GL thread (never blocks); one background worker downloads, caches on disk and builds meshes natively (dvas.cpp).
 * Contract: mesh() returns 28-byte-vertex bytes or null while loading/failed; failures retry after 30 s.
 */
final class TreeAssets {
    static final TreeAssets INSTANCE = new TreeAssets();
    static final int LODS = 3;
    private static final String SALT = "4cjLaD4jGRwlQ9U";
    private static final String HOST = "https://gspe19-ssl.ls.apple.com/asset/v3/";
    private static final long RETRY_NS = 30_000_000_000L;
    private static final okhttp3.OkHttpClient HTTP = new okhttp3.OkHttpClient.Builder()
            .connectTimeout(30, java.util.concurrent.TimeUnit.SECONDS)
            .readTimeout(30, java.util.concurrent.TimeUnit.SECONDS)
            .callTimeout(45, java.util.concurrent.TimeUnit.SECONDS).build();

    private final SecureRandom random = new SecureRandom();
    private final String sid;
    private final java.util.concurrent.ScheduledExecutorService worker = Executors.newSingleThreadScheduledExecutor(r -> {
        Thread t = new Thread(r, "tree-assets"); t.setDaemon(true); return t;
    });
    private final ConcurrentHashMap<String, Entry> entries = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, ColourEntry> materialColours = new ConcurrentHashMap<>();
    private final java.util.LinkedHashMap<String, GroundEntry> groundMaterials = new java.util.LinkedHashMap<>(16,.75f,true);
    private final java.util.HashMap<String, java.lang.ref.WeakReference<GroundImage>> groundImages = new java.util.HashMap<>();
    private final AtomicLong imageIds = new AtomicLong();
    private boolean groundCapacityReported;
    private final java.util.Set<Long> materialSourceMissing = ConcurrentHashMap.newKeySet();
    private volatile String token, version59, version60;
    private volatile File dir;
    private volatile Runnable renderAgain;
    private final AtomicInteger netFetches = new AtomicInteger(), diskHits = new AtomicInteger(),
            built = new AtomicInteger(), failures = new AtomicInteger();
    private final AtomicLong buildMsMax = new AtomicLong();
    private volatile String lastError = "";

    private static final class Entry {
        volatile byte[][] lods;          // built meshes per LOD (null = not ready)
        volatile byte[] atlas;           // ASTC 8x8 atlas of the materials' texture 0 (.astc file), null = untextured
        volatile boolean queued;
        volatile long failedAt;          // System.nanoTime() of the last failure, 0 = none
    }

    private static final class ColourEntry {
        volatile int[] colours;
        volatile boolean queued;
        volatile long failedAt;
    }

    /** Purpose: immutable native factor/image result published by the asset worker.
     * Invocation: ground and building draws. Contract: null means pending/failure;
     * factor alpha zero is a value. Texture decode never runs on GL. Verification:
     * actual material fixtures; Android bitmap execution remains a separate check. */
    static final class GroundMaterial {
        // Purpose: carry worker-observed metadata to the once-per-id GL diagnostic.
        // Invocation: assigned before volatile GroundEntry.ready publication.
        // Contract: observational only; no new decode or readiness decisions.
        // Verification: Java parse and material fixture tests.
        int diagnosticPresence, diagnosticTextureBytes;
        final float[] factor;
        final byte[] pixels;
        final int width, height;
        final float ssaoIntensity; // native key35, independent of global SSAO strength
        final Float lineWidth; // selected key10; absent uses the live native 0.2m default
        final GroundImage image;
        final long imageId;
        GroundMaterial(float[] factor, GroundImage image, float ssaoIntensity, Float lineWidth) {
            this.factor=factor; this.image=image;this.pixels=image==null?null:image.pixels;
            this.width=image==null?0:image.width;this.height=image==null?0:image.height;this.imageId=image==null?0:image.id;
            this.ssaoIntensity=ssaoIntensity;
            this.lineWidth=lineWidth;
        }
    }
    private static final class GroundEntry {
        volatile GroundMaterial[] ready;
        volatile boolean queued;
        volatile long failedAt;
        volatile String error;
        int pins, attempts;
    }
    private static final class GroundImage {
        final long id;final byte[] pixels;final int width,height;
        GroundImage(long id,byte[] pixels,int width,int height){this.id=id;this.pixels=pixels;this.width=width;this.height=height;}
    }
    /** Purpose: retain one immutable version/feature/client binding per cached tile.
     * Invocation: prepare acquires; eviction/context loss releases. Contract: ready
     * lookups index the integer zoom row without maps, keys or allocations. Pins
     * protect active entries; decoded payload and entry count have live hard budgets.
     * Verification: host binding/cache tests, no network/GL on this lookup path. */
    static final class MaterialHandle {
        final long id;final String version,key;final java.util.Map<Integer,Integer> attrs;final boolean ribbon;
        final GroundEntry entry;
        MaterialHandle(long id,String version,String key,java.util.Map<Integer,Integer> attrs,boolean ribbon,GroundEntry entry){
            this.id=id;this.version=version;this.key=key;this.attrs=attrs;this.ribbon=ribbon;this.entry=entry;
        }
    }
    MaterialHandle bindMaterial(long id,java.util.Map<Integer,Integer> attrs,boolean ribbon) {
        String version=version60;if(version==null || token==null || id==0)return null;
        java.util.Map<Integer,Integer> selected=java.util.Collections.unmodifiableMap(new java.util.TreeMap<>(attrs));
        String key=version+":"+Long.toUnsignedString(id)+":"+selected+":"+ribbon;
        synchronized(groundMaterials) {
            GroundEntry e=groundMaterials.get(key);
            if(e==null){
                trimGround(null);
                int limit=(int)com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_GROUND_CPU_ENTRIES",512);
                if(groundMaterials.size()>=limit) {
                    if(!groundCapacityReported){groundCapacityReported=true;DiagLog.log("nativeGroundMaterial pending: pinned entry budget exhausted");}
                    return null;
                }
                groundCapacityReported=false;e=new GroundEntry();groundMaterials.put(key,e);
            }
            e.pins++;return new MaterialHandle(id,version,key,selected,ribbon,e);
        }
    }
    void releaseMaterial(MaterialHandle handle) {
        if(handle==null)return;
        synchronized(groundMaterials){if(handle.entry.pins>0)handle.entry.pins--;trimGround(null);}
        Runnable again=renderAgain;if(again!=null)again.run();
    }
    private long groundBudget() {return (long)(com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_GROUND_CPU_MB",32)*(1L<<20));}
    private long groundBytes(GroundMaterial[] extra) {
        java.util.Set<GroundImage> images=java.util.Collections.newSetFromMap(new java.util.IdentityHashMap<>());
        long bytes=0;
        for(GroundEntry e:groundMaterials.values())if(e.ready!=null) {
            bytes+=e.ready.length*16L;for(GroundMaterial m:e.ready)if(m.image!=null)images.add(m.image);
        }
        if(extra!=null){bytes+=extra.length*16L;for(GroundMaterial m:extra)if(m!=null && m.image!=null)images.add(m.image);}
        for(GroundImage image:images)bytes+=image.pixels.length;return bytes;
    }
    // Called under the entry lock; active bindings are never evicted. A publication
    // that cannot fit after idle eviction fails visibly instead of exceeding budget.
    private boolean trimGround(GroundMaterial[] extra) {
        long budget=groundBudget();int limit=(int)com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_GROUND_CPU_ENTRIES",512);
        java.util.Iterator<GroundEntry> it=groundMaterials.values().iterator();
        while((groundBytes(extra)>budget || groundMaterials.size()>=limit) && it.hasNext()) {
            GroundEntry e=it.next();if(e.pins==0 && !e.queued)it.remove();
        }
        return groundBytes(extra)<=budget && groundMaterials.size()<=limit;
    }
    /** Purpose: reuse signed versioned fetch and typed DvMt resolution for every ground binding.
     * Invocation: GL lookup only schedules work; one asset worker decodes 27 integer ranges.
     * Contract: key includes every feature attribute; repeated selected image bytes share one
     * decoded RGBA array. Failures use existing automatic DiagLog delivery and retry window.
     * Visual: native factors/images replace STYL fills. Verification: material host corpus. */
    // Ribbon selection uses client0=3 and a distinct cache key; ground/building
    // selectors and cached results remain unchanged. The same worker owns decode.
    GroundMaterial material(MaterialHandle handle,float zoom) {
        if(handle==null)return null;
        long id=handle.id;String version=handle.version;java.util.Map<Integer,Integer> selected=handle.attrs;boolean ribbon=handle.ribbon;
        GroundEntry e=handle.entry;
        GroundMaterial[] ready=e.ready;
        if(ready!=null)return ready[Math.max(0,Math.min(26,(int)Math.floor(zoom)))];
        long retry=(long)(com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_GROUND_RETRY_MS",30000)*1_000_000);
        int attempts=(int)com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_GROUND_RETRY_ATTEMPTS",3);
        if(e.queued || e.attempts>=attempts || e.failedAt!=0 && System.nanoTime()-e.failedAt<retry)return null;
        e.queued=true;
        e.attempts++;
        worker.execute(()->{
            try {
                byte[] source=fetch("material",id,version,60);
                GroundMaterial[] resolved=new GroundMaterial[27];
                for(int z=0;z<resolved.length;z++) {
                    DaVinciMaterial m=DaVinciMaterial.decode(source,z,selected,ribbon?3:0);
                    GroundImage image=null;
                    if(m.texture!=null) {
                        String imageKey=version+":"+Base64.getEncoder().encodeToString(MessageDigest.getInstance("SHA-256").digest(m.texture));
                        java.lang.ref.WeakReference<GroundImage> cached=groundImages.get(imageKey);
                        if(cached!=null)image=cached.get();
                        if(image==null) {
                            android.graphics.BitmapFactory.Options options=new android.graphics.BitmapFactory.Options();
                            options.inScaled=false;options.inPremultiplied=false;
                            options.inJustDecodeBounds=true;
                            android.graphics.BitmapFactory.decodeByteArray(m.texture,0,m.texture.length,options);
                            if(options.outWidth<=0 || options.outHeight<=0 || (long)options.outWidth*options.outHeight*4>groundBudget())
                                throw new IOException("Ground image exceeds CPU payload budget");
                            synchronized(groundMaterials) {
                                trimGround(resolved);
                                if(groundBytes(resolved)+(long)options.outWidth*options.outHeight*4>groundBudget())
                                    throw new IOException("Ground image preparation exceeds remaining CPU payload budget");
                            }
                            options.inJustDecodeBounds=false;
                            android.graphics.Bitmap bitmap=android.graphics.BitmapFactory.decodeByteArray(m.texture,0,m.texture.length,options);
                            if(bitmap==null)throw new IOException("Unsupported ground texture format "+m.textureFormat);
                            try {
                                int w=bitmap.getWidth(),h=bitmap.getHeight();
                                int[] argb=new int[Math.multiplyExact(w,h)];bitmap.getPixels(argb,0,w,0,0,w,h);
                                byte[] rgba=new byte[Math.multiplyExact(argb.length,4)];
                                for(int p=0;p<argb.length;p++){int c=argb[p];rgba[p*4]=(byte)(c>>16);rgba[p*4+1]=(byte)(c>>8);rgba[p*4+2]=(byte)c;rgba[p*4+3]=(byte)(c>>>24);}
                                image=new GroundImage(imageIds.incrementAndGet(),rgba,w,h);
                                groundImages.values().removeIf(ref->ref.get()==null);
                                groundImages.put(imageKey,new java.lang.ref.WeakReference<>(image));
                            } finally {bitmap.recycle();}
                        }
                    }
                    resolved[z]=new GroundMaterial(m.factor,image,m.ssaoIntensity,m.lineWidth);
                    resolved[z].diagnosticPresence=m.diagnosticPresence;
                    resolved[z].diagnosticTextureBytes=m.texture==null?0:m.texture.length;
                }
                synchronized(groundMaterials) {
                    if(!trimGround(resolved))throw new IOException("Pinned ground materials exhaust CPU payload budget");
                    e.ready=resolved;e.failedAt=0;e.error=null;
                }
                DiagLog.log("nativeGroundMaterial id="+Long.toUnsignedString(id)+" resolved attrs="+selected);
                Runnable again=renderAgain;if(again!=null)again.run();
            } catch(IOException|RuntimeException|GeneralSecurityException error) {
                e.failedAt=System.nanoTime();e.error=error.toString();
                DiagLog.log("nativeGroundMaterial id="+Long.toUnsignedString(id)+" attempt="+e.attempts+" terminal="+(e.attempts>=attempts)+" failed="+error);
                if(e.attempts<attempts)worker.schedule(()->{Runnable again=renderAgain;if(again!=null)again.run();},retry,java.util.concurrent.TimeUnit.NANOSECONDS);
            } finally {e.queued=false;}
        });
        return null;
    }
    // Purpose/invocation: classify a null material lookup without scheduling work.
    // Contract: volatile worker state only; failure remains governed by existing retry.
    // Verification: existing readiness owner and Java parse.
    static boolean diagnosticFailed(MaterialHandle h) { return h!=null && h.entry.ready==null && h.entry.failedAt!=0; }

    /** Purpose: asynchronously resolve native building/crosswalk albedo through the existing signed cache.
     * Invocation: 3D renderer only; null means pending/failure, including distinct valid RGBA zero.
     * Contract: version-qualified cache, one worker, 30-second retry, no GL-thread IO or parsing.
     * Integer zoom boundaries are sampled half-open; selectors are day=0, emphasis=1, GroundMode=1.
     * Verification: actual pinned DvMt host fixtures; Android rendering remains a separate check. */
    Integer materialColour(long id, float zoom) {
        String version = version60;
        if (version == null || token == null) {
            if (materialSourceMissing.add(id))
                DiagLog.log("nativeMaterial id=" + Long.toUnsignedString(id) + " fallback=manifest-unavailable");
            return null;
        }
        ColourEntry e = materialColours.computeIfAbsent(version + ":" + Long.toUnsignedString(id), k -> new ColourEntry());
        int[] ready = e.colours;
        if (ready != null) return ready[Math.max(0, Math.min(26, (int) Math.floor(zoom)))];
        if (e.queued || e.failedAt != 0 && System.nanoTime() - e.failedAt < RETRY_NS) return null;
        e.queued = true;
        DiagLog.log("nativeMaterial id=" + Long.toUnsignedString(id) + " fallback=loading");
        worker.execute(() -> {
            try {
                byte[] data = fetch("material", id, version, 60);
                int[] colours = new int[27];
                for (int z = 0; z < colours.length; z++) colours[z] = nativeColour(data, z);
                e.colours = colours; e.failedAt = 0;
                DiagLog.log("nativeMaterial id=" + Long.toUnsignedString(id) + " resolved z16="
                        + Integer.toHexString(colours[16]) + " z17=" + Integer.toHexString(colours[17]));
                Runnable again = renderAgain;
                if (again != null) again.run();
            } catch (IOException | RuntimeException error) {
                e.failedAt = System.nanoTime();
                DiagLog.log("nativeMaterial id=" + Long.toUnsignedString(id) + " fallback=fetch-or-decode-failed "
                        + error.getClass().getSimpleName());
            } finally { e.queued = false; }
        });
        return null;
    }

    /** Purpose: select ordinary daytime DaVinci material colour, preserving one-based parent inheritance.
     * Invocation: material worker and host fixture probe. Contract: most-specific matching selector record;
     * absent RGB key 27 inherits independently of RGBA key 8; missing both resolves white. Parent cycles and
     * invalid references fail explicitly. Existing numeric tree-variant selection remains unchanged.
     * Verification: both Queensboro materials and the crosswalk at native zoom boundaries. */
    static int nativeColour(byte[] data, int zoom) throws IOException {
        // Purpose: share C's typed optional/parent/alpha26 resolver rather than a
        // zero-sentinel colour parser. Contract: integer palette keeps its existing
        // byte quantization; presence travels separately. Verification: real DvMt corpus.
        float[] f=DaVinciMaterial.decode(data,zoom,java.util.Collections.emptyMap()).factor;
        int[] c=new int[4];for(int i=0;i<4;i++)c[i]=(int)(Math.max(0,Math.min(1,f[i]))*255);
        return c[3]<<24|c[0]<<16|c[1]<<8|c[2];
    }

    private TreeAssets() {
        StringBuilder digits = new StringBuilder(40);
        for (int i = 0; i < 40; i++) digits.append((char) ('0' + random.nextInt(10)));
        sid = digits.toString();
    }

    void setDir(File value) { dir = value; }
    void setRenderAgain(Runnable value) { renderAgain = value; }
    /** Called by NativeTileClient after each manifest refresh; null versions mean the tileset is absent. */
    void setSource(String manifestToken, String style59, String style60) {
        token = manifestToken; version59 = style59; version60 = style60;
        Runnable again=renderAgain;if(again!=null)again.run();
    }
    boolean available() { return token != null && version59 != null && version60 != null; }

    static int variant() { return (int) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_MATERIAL_VARIANT", -1d); }
    static int colourZoom() { return (int) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_COLOUR_ZOOM", 16d); }
    static String key(long asset, long map, int variant, int zoom) {
        return Long.toHexString(asset) + ":" + Long.toHexString(map) + ":" + variant + ":" + zoom;
    }

    /** GL thread: the built mesh for this key/LOD, or null (queues the build once; never blocks). */
    byte[] mesh(String key, long asset, long map, int variant, int zoom, int lod) {
        Entry e = entries.computeIfAbsent(key, k -> new Entry());
        byte[][] ready = e.lods;
        if (ready != null) return ready[Math.max(0, Math.min(lod, ready.length - 1))];
        if (e.queued || !available()) return null;
        if (e.failedAt != 0 && System.nanoTime() - e.failedAt < RETRY_NS) return null;
        e.queued = true;
        worker.execute(() -> build(e, asset, map, variant, zoom));
        return null;
    }

    /** GL thread: the atlas for a key whose mesh() is ready, or null (no textures). */
    byte[] atlas(String key) { Entry e = entries.get(key); return e == null ? null : e.atlas; }

    private void build(Entry e, long asset, long map, int variant, int zoom) {
        long started = System.nanoTime();
        try {
            try { System.loadLibrary("iosmaps_renderer"); } catch (UnsatisfiedLinkError error) { throw new IOException("Native decoder unavailable", error); }
            byte[] model = fetch("model", asset, version59, 59);
            long[] materials = modelMaterials(model, map);
            if (materials == null || materials.length == 0) throw new IOException("Model " + Long.toHexString(asset) + " binds nothing for map " + Long.toHexString(map));
            int[] argb = new int[materials.length];
            byte[][] textures = new byte[materials.length][];
            for (int i = 0; i < materials.length; i++) {
                byte[] material = fetch("material", materials[i], version60, 60);
                textures[i] = firstTexture(material);
                // Textured: shader = texture x this colour (tree textures are pure grey, all 43 surveyed); a textured
                // material without a colour (landmarks: no sheet key 8) gets white, not the grey fallback.
                argb[i] = baseColour(material, variant, zoom, textures[i] != null ? 0xffffffff : 0xff808080);
            }
            float[] rects = new float[materials.length * 4];
            byte[] atlas = atlas(textures, rects);
            byte[][] lods = new byte[LODS][];
            for (int lod = 0; lod < LODS; lod++) {
                lods[lod] = buildMesh(model, map, lod, materials, argb, rects);
                if (lods[lod] == null) throw new IOException("Empty tree mesh lod " + lod);
            }
            e.atlas = atlas; e.lods = lods; e.failedAt = 0;
            built.incrementAndGet();
            buildMsMax.accumulateAndGet((System.nanoTime() - started) / 1_000_000, Math::max);
            Runnable again = renderAgain;
            if (again != null) again.run();
        } catch (IOException | RuntimeException failed) {
            e.failedAt = System.nanoTime();
            failures.incrementAndGet();
            String message = failed.getClass().getSimpleName() + ":" + failed.getMessage();
            lastError = message.length() > 160 ? message.substring(0, 160) : message;
            DiagLog.log("treeAssets fail asset=" + Long.toHexString(asset) + " map=" + Long.toHexString(map) + " " + lastError);
        } finally { e.queued = false; }
    }

    /** One asset: disk cache, else signed GET (gzip unwrapped), written back to disk. */
    private byte[] fetch(String kind, long id, String version, int style) throws IOException {
        File folder = dir;
        File file = folder == null ? null : new File(folder, kind + "_" + Long.toHexString(id) + "_" + version + ".bin");
        if (file != null && file.isFile()) {
            try { byte[] bytes = java.nio.file.Files.readAllBytes(file.toPath()); diskHits.incrementAndGet(); return bytes; }
            catch (IOException unreadable) { file.delete(); }
        }
        String url = HOST + kind + "/" + Long.toUnsignedString(id) + "/" + version + "?style=" + style + "&preflight=2";
        okhttp3.Request request = new okhttp3.Request.Builder().url(sign(url)).build();
        byte[] body;
        try (okhttp3.Response response = HTTP.newCall(request).execute()) {
            if (response.code() != 200 || response.body() == null)
                throw new IOException(kind + " " + Long.toHexString(id) + " HTTP " + response.code());
            body = response.body().bytes();
        }
        if (body.length > 2 && (body[0] & 0xff) == 0x1f && (body[1] & 0xff) == 0x8b) {
            try (InputStream in = new java.util.zip.GZIPInputStream(new java.io.ByteArrayInputStream(body));
                 ByteArrayOutputStream out = new ByteArrayOutputStream()) {
                byte[] buffer = new byte[8192];
                for (int n; (n = in.read(buffer)) != -1;) {
                    if (out.size() + n > (16 << 20)) throw new IOException("Asset too large");
                    out.write(buffer, 0, n);
                }
                body = out.toByteArray();
            }
        }
        netFetches.incrementAndGet();
        if (file != null) {
            File temp = new File(file.getPath() + ".tmp");
            try { java.nio.file.Files.write(temp.toPath(), body); if (!temp.renameTo(file)) temp.delete(); }
            catch (IOException ignored) { temp.delete(); }
        }
        return body;
    }

    /** Apple asset URL signer (same scheme as AppleFlyoverSource.sign, plus the sid parameter inside the signed text). */
    private String sign(String url) throws IOException {
        String alphabet = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
        StringBuilder nonce = new StringBuilder(16);
        for (int i = 0; i < 16; i++) nonce.append(alphabet.charAt(random.nextInt(alphabet.length())));
        long expiry = System.currentTimeMillis() / 1000 + 4200;
        URL parsed = new URL(url);
        String signed = parsed.getPath() + "?" + parsed.getQuery() + "&sid=" + sid;
        String access;
        try {
            byte[] key = MessageDigest.getInstance("SHA-256").digest((SALT + token + nonce).getBytes(StandardCharsets.US_ASCII));
            Cipher cipher = Cipher.getInstance("AES/CBC/PKCS5Padding");
            cipher.init(Cipher.ENCRYPT_MODE, new SecretKeySpec(key, "AES"), new IvParameterSpec(new byte[16]));
            byte[] enc = cipher.doFinal((signed + expiry + nonce).getBytes(StandardCharsets.US_ASCII));
            access = expiry + "_" + nonce + "_" + Base64.getEncoder().encodeToString(enc);
        } catch (GeneralSecurityException error) { throw new IOException("Asset signing unavailable", error); }
        StringBuilder encoded = new StringBuilder();
        for (char ch : access.toCharArray()) {
            if ((ch < 128 && Character.isLetterOrDigit(ch)) || "_.-~".indexOf(ch) >= 0) encoded.append(ch);
            else encoded.append('%').append(String.format(java.util.Locale.US, "%02X", (int) ch));
        }
        return url + "&sid=" + sid + "&accessKey=" + encoded;
    }

    /** DvMt base colour: material[variant] key 8 (kind 0 RGBA / kind 7 RGB) if variant >= 0 and present, else the
     *  sheet's key 8, else grey. A ranged colour uses the range containing {@code zoom}, else its first range. */
    static int baseColour(byte[] data, int variant, int zoom, int fallback) throws IOException {
        ByteBuffer in = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        try {
            if (data.length < 20 || data[0] != 'D' || data[1] != 'v' || data[2] != 'M' || data[3] != 't') throw new IOException("Not a DvMt material");
            in.position(4);
            int version = in.getInt();
            in.getLong(); in.getShort();
            Integer sheet = properties(in, version, zoom), chosen = null;
            int count = in.getShort() & 0xffff;
            for (int m = 0; m < count; m++) {
                if (version >= 19) in.getShort();
                int pairs = in.getShort() & 0xffff;
                in.position(in.position() + pairs * 6);
                Integer colour = properties(in, version, zoom);
                if (version >= 20) varint(in);
                if (m == variant) chosen = colour;
            }
            if (chosen != null) return chosen;
            return sheet != null ? sheet : fallback;
        } catch (java.nio.BufferUnderflowException | IllegalArgumentException bad) { throw new IOException("Truncated DvMt material", bad); }
    }

    /** DvMt texture table entry 0 if it is an ASTC 8x8 file (magic 13 AB A1 5C), else null. Walks the same grammar as
     *  baseColour, then the table: u8 count; per texture u32 flags, u8 format (1 = ASTC), u8 tag, varint length, bytes. */
    static byte[] firstTexture(byte[] data) {
        ByteBuffer in = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        try {
            if (data.length < 20 || data[0] != 'D' || data[1] != 'v' || data[2] != 'M' || data[3] != 't') return null;
            in.position(4);
            int version = in.getInt();
            in.getLong(); in.getShort();
            properties(in, version, 16);
            int count = in.getShort() & 0xffff;
            for (int m = 0; m < count; m++) {
                if (version >= 19) in.getShort();
                int pairs = in.getShort() & 0xffff;
                in.position(in.position() + pairs * 6);
                properties(in, version, 16);
                if (version >= 20) varint(in);
            }
            if (!in.hasRemaining()) return null;
            int textures = in.get() & 0xff;
            if (textures == 0) return null;
            in.getInt();
            int format = in.get() & 0xff;
            in.get();
            long length = varint(in);
            if (format != 1 || length < 16 || length > in.remaining()) return null;
            byte[] payload = new byte[(int) length];
            in.get(payload);
            boolean astc8 = (payload[0] & 0xff) == 0x13 && (payload[1] & 0xff) == 0xab && (payload[2] & 0xff) == 0xa1
                    && (payload[3] & 0xff) == 0x5c && payload[4] == 8 && payload[5] == 8 && payload[6] == 1;
            return astc8 ? payload : null;
        } catch (IOException | java.nio.BufferUnderflowException | IllegalArgumentException bad) { return null; }
    }

    private static int le24(byte[] b, int o) { return (b[o] & 0xff) | (b[o + 1] & 0xff) << 8 | (b[o + 2] & 0xff) << 16; }

    /** Stacks the ASTC 8x8 textures (null = none) top to bottom into one .astc file; rects[4i..] = u0, v0, du, dv of
     *  texture i inset by half a texel (0 = untextured). Height capped at 8192 px (later textures stay untextured). */
    static byte[] atlas(byte[][] textures, float[] rects) {
        int width = 0, height = 0;
        for (int i = 0; i < textures.length; i++) {
            byte[] t = textures[i];
            if (t == null) continue;
            int w = le24(t, 7), h = le24(t, 10);
            if (w <= 0 || h <= 0 || w % 8 != 0 || h % 8 != 0 || t.length != 16 + (w / 8) * (h / 8) * 16 || height + h > 8192) {
                textures[i] = null; continue;
            }
            width = Math.max(width, w); height += h;
        }
        if (height == 0) return null;
        int bw = width / 8;
        byte[] out = new byte[16 + bw * (height / 8) * 16];
        int y = 0;
        for (int i = 0; i < textures.length; i++) {
            byte[] t = textures[i];
            if (t == null) continue;
            if (y == 0) System.arraycopy(t, 0, out, 0, 16);
            int w = le24(t, 7), h = le24(t, 10), tw = w / 8;
            for (int r = 0; r < h / 8; r++) {
                int src = 16 + r * tw * 16, dst = 16 + ((y / 8 + r) * bw) * 16;
                System.arraycopy(t, src, out, dst, tw * 16);
                for (int c = tw; c < bw; c++) System.arraycopy(t, src + (tw - 1) * 16, out, dst + c * 16, 16);
            }
            rects[i * 4] = 0.5f / width; rects[i * 4 + 1] = (y + 0.5f) / height;
            rects[i * 4 + 2] = (w - 1f) / width; rects[i * 4 + 3] = (h - 1f) / height;
            y += h;
        }
        for (int k = 0; k < 3; k++) {   // header dims: 24-bit LE width, height, depth 1
            int v = k == 0 ? width : k == 1 ? height : 1;
            out[7 + k * 3] = (byte) v; out[8 + k * 3] = (byte) (v >> 8); out[9 + k * 3] = (byte) (v >> 16);
        }
        return out;
    }

    private static Integer properties(ByteBuffer in, int version, int zoom) throws IOException {
        return properties(in, version, zoom, 8, false);
    }

    // Purpose: retain the legacy numeric tree-variant property grammar with explicit
    // absence. Contract: null is absent, integer zero is real RGBA; legacy inclusive
    // range/first-range fallback is unchanged. Native selection uses DaVinciMaterial.
    // Invocation: tree variant/texture readers. Verification: host material fixtures.
    private static Integer properties(ByteBuffer in, int version, int zoom, int wantedKey, boolean halfOpen) throws IOException {
        int count = in.getShort() & 0xffff;
        Integer colour = null;
        for (int p = 0; p < count; p++) {
            int kind = in.get() & 0xff;
            long size = version >= 21 ? varint(in) : 0;
            if (kind >= 10) { in.position(in.position() + (int) size); continue; }
            int key = in.get() & 0xff, flag = in.get() & 0xff;
            int ranges = flag == 0 ? 1 : in.get() & 0xff;
            Integer first = null, inRange = null;
            for (int r = 0; r < ranges; r++) {
                int start = 0, end = 24;
                if (flag != 0) { start = in.get() & 0xff; end = in.get() & 0xff; }
                int value = value(in, kind);
                if (key == wantedKey && (kind == 0 || kind == 7)) {
                    if (r == 0) first = value;
                    if (inRange == null && zoom >= start && (zoom < end || zoom == end && (!halfOpen || r == ranges - 1))) inRange = value;
                }
            }
            if (key == wantedKey && (kind == 0 || kind == 7)) colour = inRange != null ? inRange : first;
        }
        return colour;
    }

    /** Reads one property value; returns ARGB for colour kinds 0/7, else 0 (skipped by exact size per kind). */
    private static int value(ByteBuffer in, int kind) throws IOException {
        switch (kind) {
            case 0: { int r = in.get() & 0xff, g = in.get() & 0xff, b = in.get() & 0xff, a = in.get() & 0xff;
                      return (a << 24) | (r << 16) | (g << 8) | b; }
            case 7: { int r = in.get() & 0xff, g = in.get() & 0xff, b = in.get() & 0xff;
                      return 0xff000000 | (r << 16) | (g << 8) | b; }
            case 1: case 4: in.get(); return 0;
            case 2: case 3: in.getInt(); return 0;
            case 5: in.position(in.position() + 8); return 0;
            case 9: in.position(in.position() + 12); return 0;
            case 6: { int n = in.get() & 0xff; in.position(in.position() + n * 8); return 0; }
            case 8: { int n = in.get() & 0xff; in.position(in.position() + n * 7); return 0; }
            default: throw new IOException("Unknown DvMt property kind " + kind);
        }
    }

    private static long varint(ByteBuffer in) throws IOException {
        long value = 0;
        for (int shift = 0; shift < 70; shift += 7) {
            int b = in.get() & 0xff;
            value |= (long) (b & 127) << shift;
            if (b < 128) return value;
        }
        throw new IOException("Unterminated varint");
    }

    String diag() {
        return "src=" + (available() ? "ok" : "none") + " net=" + netFetches.get() + " disk=" + diskHits.get()
                + " built=" + built.get() + " fail=" + failures.get() + " buildMsMax=" + buildMsMax.get()
                + (lastError.isEmpty() ? "" : " lastErr=" + lastError);
    }

    static native long[] modelMaterials(byte[] dvas, long mapKey) throws IOException;
    static native byte[] buildMesh(byte[] dvas, long mapKey, int lod, long[] materialIds, int[] argb, float[] rects) throws IOException;
}
