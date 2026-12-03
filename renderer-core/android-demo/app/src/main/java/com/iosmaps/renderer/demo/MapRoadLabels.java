package com.iosmaps.renderer.demo;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.opengl.GLES30;
import android.opengl.GLUtils;
import android.util.TypedValue;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Purpose: draw real tile street names inside the map frame, avoiding independent UI-overlay drift.
 * Invocation: NativeGpuRenderer's last GL pass, using its exact Scene, viewport and drawn/held tiles.
 * Contract: constructor captures font metrics; GL thread alone owns layout, textures and cache afterward.
 * Tile-local XY-up anchors retain the existing camera projection and collision policy. Text images
 * are reused across gestures; raster work is time-sliced, with follow-up frames for pending names.
 * Native begin() resets GL state next frame. Abandon only after context loss or render-thread join.
 * Visual: centered dark sans-serif names with a pale halo, rotated along the road tangent;
 * this provisional typography is not a claim of exact Apple label layout.
 * Verification: Java parsing and source/projection checks; Android GL/presentation remains UNVERIFIED.
 */
final class MapRoadLabels {
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint halo = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final ArrayList<RectF> occupied = new ArrayList<>();
    private final float[] anchor = new float[2], tangent = new float[2];
    private final LinkedHashMap<String, Glyph> glyphs = new LinkedHashMap<>(32, 0.75f, true);
    private final HashSet<String> wanted = new HashSet<>();
    private final RoadLabelFade fades = new RoadLabelFade();
    private final RoadLabelOcclusion occlusion = new RoadLabelOcclusion();
    private final FloatBuffer quad = ByteBuffer.allocateDirect(16 * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
    private final float[] vertices = new float[16];
    private final int[] names = new int[1];
    private static final long CACHE_BYTES = 16L << 20;
    private static final long RASTER_BUDGET_NS = 2_000_000L;
    private static final float RASTER_TEXT_SP = 13f;
    // Native PID9 fallback: kDefaultLabelHeightMedium, VectorKit24B156 at0x1b7734008 =10.0f.
    // This supplies the fallback only; per-style font/context scaling remains a separate contract.
    private static final float NATIVE_DEFAULT_TEXT_SP = 10f;
    private long cacheBytes, rasterStarted;
    private float textScale = NATIVE_DEFAULT_TEXT_SP / RASTER_TEXT_SP;
    private int program, vao, vbo, maxTexture, width, height, rasterCount, opacityUniform;

    MapRoadLabels(Context context) {
        float density = context.getResources().getDisplayMetrics().density;
        fill.setColor(0xff505963);
        fill.setTextSize(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_SP, RASTER_TEXT_SP,
                context.getResources().getDisplayMetrics()));
        fill.setTextAlign(Paint.Align.CENTER);
        halo.set(fill);
        halo.setColor(0xfff9f5ed);
        halo.setStyle(Paint.Style.STROKE);
        halo.setStrokeWidth(3f * density);
        halo.setStrokeJoin(Paint.Join.ROUND);
    }

    // Purpose: submit names in the same surface buffer as their roads.
    // Invocation: final pass in NativeGpuRenderer.onDrawFrame; true requests pending upload/query/fade frames.
    // Contract: native style lower <= rounded zoom < upper is tested before projection/collision/upload;
    // the renderer supplies its same-frame map zoom. Only actual drawn tiles participate, including clipped fallback coverage. Texture cache
    // evicts off-scene names first; like the map cache, current coverage stays pinned above the soft budget.
    // Fade clocks begin only after glyph admission and use name/world-anchor identity, never camera/texture IDs.
    // TESTAPP_LABEL_FADE_MS uses the existing live rules reader (300 ms default, zero disables); active clocks
    // keep their starting duration. Exact anchors survive same-placement tile rebuilds; different anchors are new placements.
    // Rejected placements retain only their name/world anchor/tangent until fade-out completes.
    // Depth-tested native antenna probes gate admission before fade clocks; camera matrix/depth revision
    // come from the same rendered frame. Word quads preserve native whole-label visibility semantics.
    // Visual: names and halos ease in/out together; ordinary redraws preserve opacity.
    // Verification: parser/order/projection checks; GL output and phone gestures await authorized build.
    boolean draw(NativeGpuRenderer.Scene snapshot, List<NativeGpuRenderer.Tile> tiles, int width, int height, float zoom,
                 float[] camera, long depthVersion) {
        if (width <= 0 || height <= 0) return false;
        this.width = width; this.height = height;
        wanted.clear();
        for (NativeGpuRenderer.Tile tile : tiles)
            for (NativeMapGeometry.RoadLabel label : tile.geometry.labels) wanted.add(label.text);
        if (wanted.isEmpty() && fades.isEmpty() && occlusion.isEmpty()) { trim(); return false; }
        initialize();
        occlusion.beginFrame(snapshot, camera, depthVersion, width, height);
        GLES30.glDisable(GLES30.GL_DEPTH_TEST); GLES30.glDisable(GLES30.GL_STENCIL_TEST);
        GLES30.glDisable(GLES30.GL_SCISSOR_TEST); GLES30.glDisable(GLES30.GL_CULL_FACE);
        GLES30.glEnable(GLES30.GL_BLEND);
        GLES30.glBlendFunc(GLES30.GL_ONE, GLES30.GL_ONE_MINUS_SRC_ALPHA); // Canvas bitmaps are premultiplied
        GLES30.glUseProgram(program); GLES30.glBindVertexArray(vao);
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo); GLES30.glActiveTexture(GLES30.GL_TEXTURE0);
        rasterStarted = System.nanoTime(); rasterCount = 0;
        double fadeMillis = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_FADE_MS", 300d);
        // Purpose: reduce road-name coverage without admitting additional labels into the freed space.
        // Invocation: every map frame through the existing live rules reader, including outgoing fades.
        // Contract: retain 13sp cached rasters; TESTAPP_LABEL_TEXT_SP controls displayed size (native10 fallback).
        // Collision footprints never shrink below their original size. No new zoom eligibility rule.
        // Visual: smaller text and halo stay attached to the same road anchor throughout both fades.
        // Verification: Java parsing and call-site/diff review; phone presentation remains unverified.
        double textSp = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_TEXT_SP", NATIVE_DEFAULT_TEXT_SP);
        textScale = Double.isFinite(textSp) && textSp > 0d && textSp <= Float.MAX_VALUE
                ? (float) textSp / RASTER_TEXT_SP : NATIVE_DEFAULT_TEXT_SP / RASTER_TEXT_SP;
        double deadband = Math.max(0d, com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_DIRECTION_EPS", 0.01d));
        fades.beginFrame(rasterStarted, (long) (Math.max(0d, fadeMillis) * 1_000_000d));
        boolean deferred = false;
        occupied.clear();
        double distance = height * 0.5 / Math.tan(Math.toRadians(NativeGpuRenderer.BUILDING_FOV_DEG) / 2);
        double cb = Math.cos(snapshot.bearing), sb = Math.sin(snapshot.bearing);
        double cp = Math.cos(snapshot.pitch), sp = Math.sin(snapshot.pitch);
        float labelZoom = Math.max(0f, Math.round(zoom * 100f) * 0.01f);
        for (NativeGpuRenderer.Tile tile : tiles) {
            for (NativeMapGeometry.RoadLabel label : tile.geometry.labels) {
                if (!(label.minZoom <= labelZoom && labelZoom < label.maxZoom)) continue;
                float down = 1f - label.y; // coverage clips are Y-down; decoded road coordinates are Y-up
                if (label.x < tile.left || label.x > tile.right || down < tile.top || down > tile.bottom)
                    continue;
                if (!project(snapshot, tile, label.x, label.y, distance, cb, sb, cp, sp, anchor)
                        || !project(snapshot, tile, label.x + label.dx, label.y + label.dy,
                                distance, cb, sb, cp, sp, tangent)) continue;
                float vx = tangent[0] - anchor[0], vy = tangent[1] - anchor[1];
                if (vx * vx + vy * vy < 1f) continue;
                float angle = (float) Math.toDegrees(Math.atan2(vy, vx));
                float spacingScale = Math.max(1f, textScale);
                float textWidth = fill.measureText(label.text) * spacingScale;
                float textHeight = fill.getTextSize() * spacingScale;
                double radians = Math.toRadians(angle);
                float boxWidth = (float) (Math.abs(Math.cos(radians)) * textWidth + Math.abs(Math.sin(radians)) * textHeight);
                float boxHeight = (float) (Math.abs(Math.sin(radians)) * textWidth + Math.abs(Math.cos(radians)) * textHeight);
                RectF box = new RectF(anchor[0] - boxWidth / 2 - 3, anchor[1] - boxHeight / 2 - 3,
                        anchor[0] + boxWidth / 2 + 3, anchor[1] + boxHeight / 2 + 3);
                if (box.right < 0 || box.left > width || box.bottom < 0 || box.top > height) continue;
                boolean overlaps = false;
                for (RectF used : occupied) if (RectF.intersects(box, used)) { overlaps = true; break; }
                if (overlaps) continue;
                Glyph glyph = glyph(label.text);
                if (glyph == null) { deferred = true; continue; }
                double wx = tile.x + label.x * tile.span, wy = tile.y + tile.span - label.y * tile.span;
                double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * (tile.y + tile.span / 2) / 4096.0)));
                double ppm = snapshot.unit * 4096.0 / (40075016.686 * Math.cos(lat));
                // Native antenna admission tests shared mesh depth, with color/depth writes disabled.
                // Unknown first results wait; occluded placements use the existing fade-out path.
                boolean visible = occlusion.visible(label.text, wx, wy, ppm);
                GLES30.glUseProgram(program); GLES30.glBindVertexArray(vao);
                GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo);
                if (!visible) continue;
                occupied.add(box);
                float opacity = fades.opacity(label.text, tile.x + label.x * tile.span,
                        tile.y + tile.span - label.y * tile.span, label.dx * tile.span, -label.dy * tile.span);
                if (opacity < 1f) deferred = true;
                angle = fades.angle(label.text, wx, wy, angle,
                        (cb * label.dx - sb * label.dy) / Math.hypot(label.dx, label.dy), deadband);
                drawGlyph(glyph, angle, opacity);
            }
        }
        for (RoadLabelFade.Placement label : fades.endFrame()) {
            wanted.add(label.text); // pin the existing word texture until the exit completes
            deferred = true;
            Glyph glyph = glyphs.get(label.text);
            if (glyph == null) throw new IllegalStateException("Missing fading label texture");
            if (!projectWorld(snapshot, label.x, label.y, distance, cb, sb, cp, sp, anchor)
                    || !projectWorld(snapshot, label.x + label.dx, label.y + label.dy,
                            distance, cb, sb, cp, sp, tangent)) continue;
            float vx = tangent[0] - anchor[0], vy = tangent[1] - anchor[1];
            if (vx * vx + vy * vy >= 1f) drawGlyph(glyph, RoadLabelFade.angle(label,
                    (float) Math.toDegrees(Math.atan2(vy, vx)),
                    (cb * label.dx + sb * label.dy) / Math.hypot(label.dx, label.dy), deadband), label.opacity);
        }
        deferred |= occlusion.endFrame();
        trim();
        int error = GLES30.glGetError();
        if (error != GLES30.GL_NO_ERROR) throw new IllegalStateException("Road label GL error " + error);
        return deferred;
    }

    // Purpose: reuse complete shaped words, including fallback-font glyphs, without rasterizing on each pan.
    // Invocation: first visible use of a street name on the GL thread; no retained CPU Bitmap.
    // Contract: at least one new word per frame; further work waits after the raster budget. Hardware
    // texture limits fail through the existing map status/error uploader rather than silently dropping text.
    // Verification: API signatures and cache/source checks; actual texture uploads pending Android build.
    private Glyph glyph(String text) {
        Glyph cached = glyphs.get(text);
        if (cached != null) return cached;
        if (rasterCount > 0 && System.nanoTime() - rasterStarted >= RASTER_BUDGET_NS) return null;
        float padding = halo.getStrokeWidth() + 2f, advance = fill.measureText(text);
        Paint.FontMetrics metrics = fill.getFontMetrics();
        int w = Math.max(1, (int) Math.ceil(advance + 2 * padding));
        int h = Math.max(1, (int) Math.ceil(metrics.bottom - metrics.top + 2 * padding));
        if (w > maxTexture || h > maxTexture) throw new IllegalArgumentException("Road label exceeds texture size");
        Bitmap bitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        int texture = 0;
        try {
            Canvas canvas = new Canvas(bitmap);
            canvas.drawText(text, padding + advance / 2, padding - metrics.top, halo);
            canvas.drawText(text, padding + advance / 2, padding - metrics.top, fill);
            GLES30.glGenTextures(1, names, 0); texture = names[0];
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, texture);
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MIN_FILTER, GLES30.GL_LINEAR);
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MAG_FILTER, GLES30.GL_LINEAR);
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_S, GLES30.GL_CLAMP_TO_EDGE);
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_T, GLES30.GL_CLAMP_TO_EDGE);
            GLUtils.texImage2D(GLES30.GL_TEXTURE_2D, 0, bitmap, 0);
            Glyph value = new Glyph(texture, w, h, -advance / 2 - padding,
                    metrics.top - padding + fill.getTextSize() * 0.34f);
            glyphs.put(text, value); cacheBytes += value.bytes(); rasterCount++;
            return value;
        } catch (RuntimeException error) {
            if (texture != 0) { names[0] = texture; GLES30.glDeleteTextures(1, names, 0); }
            throw error;
        } finally { bitmap.recycle(); }
    }

    // Purpose: draw the cached word at the already-projected road anchor in this frame's viewport.
    // Contract: screen Y-down positions become NDC here; bitmap first row is texture v=0. One reusable
    // 64-byte vertex buffer, owned VAO, no native tile buffer mutation or per-word GL state queries.
    // Opacity multiplies the entire premultiplied RGBA sample, preserving halo/text colors while fading.
    // Visual: frame-wide textScale reduces the complete word/halo about its road anchor; the same
    // transform applies to incoming and outgoing words without restarting opacity. Phone pixels unverified.
    private void drawGlyph(Glyph glyph, float angle, float opacity) {
        double radians = Math.toRadians(angle), c = Math.cos(radians), s = Math.sin(radians);
        for (int i = 0; i < 4; i++) {
            float u = i & 1, v = i >> 1;
            double x = (glyph.left + u * glyph.width) * textScale;
            double y = (glyph.top + v * glyph.height) * textScale;
            vertices[4 * i] = (float) (2 * (anchor[0] + c * x - s * y) / width - 1);
            vertices[4 * i + 1] = (float) (1 - 2 * (anchor[1] + s * x + c * y) / height);
            vertices[4 * i + 2] = u; vertices[4 * i + 3] = v;
        }
        quad.clear(); quad.put(vertices); quad.flip();
        GLES30.glBufferSubData(GLES30.GL_ARRAY_BUFFER, 0, 64, quad);
        GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, glyph.texture);
        GLES30.glUniform1f(opacityUniform, opacity);
        GLES30.glDrawArrays(GLES30.GL_TRIANGLE_STRIP, 0, 4);
    }

    private void trim() {
        Iterator<Map.Entry<String, Glyph>> entries = glyphs.entrySet().iterator();
        while (cacheBytes > CACHE_BYTES && entries.hasNext()) {
            Map.Entry<String, Glyph> entry = entries.next();
            if (wanted.contains(entry.getKey())) continue;
            Glyph glyph = entry.getValue(); names[0] = glyph.texture;
            GLES30.glDeleteTextures(1, names, 0); cacheBytes -= glyph.bytes(); entries.remove();
        }
    }

    // Purpose: create the current context's text shader and reusable quad resources once.
    // Invocation: first nonempty label pass after context creation; compile/link errors reach map status.
    // Contract: native frame begin owns subsequent state reset. No cross-context IDs survive abandon().
    // Verification: GLES signatures/source review; runtime shader validation awaits authorized APK build.
    private void initialize() {
        if (program != 0) return;
        int vertex = shader(GLES30.GL_VERTEX_SHADER, "#version 300 es\nlayout(location=0) in vec4 aQuad; out vec2 uv; void main(){gl_Position=vec4(aQuad.xy,0.0,1.0);uv=aQuad.zw;}");
        int fragment = 0, candidate = 0;
        try {
            fragment = shader(GLES30.GL_FRAGMENT_SHADER, "#version 300 es\nprecision mediump float; in vec2 uv; uniform sampler2D image; uniform float opacity; out vec4 color; void main(){color=texture(image,uv)*opacity;}");
            candidate = GLES30.glCreateProgram();
            GLES30.glAttachShader(candidate, vertex); GLES30.glAttachShader(candidate, fragment);
            GLES30.glLinkProgram(candidate); GLES30.glGetProgramiv(candidate, GLES30.GL_LINK_STATUS, names, 0);
            if (names[0] == 0) throw new IllegalStateException("Road label link: " + GLES30.glGetProgramInfoLog(candidate));
            GLES30.glUseProgram(candidate);
            int image = GLES30.glGetUniformLocation(candidate, "image");
            if (image < 0) throw new IllegalStateException("Missing road label texture uniform");
            GLES30.glUniform1i(image, 0);
            opacityUniform = GLES30.glGetUniformLocation(candidate, "opacity");
            if (opacityUniform < 0) throw new IllegalStateException("Missing road label opacity uniform");
            GLES30.glGenVertexArrays(1, names, 0); vao = names[0]; GLES30.glBindVertexArray(vao);
            GLES30.glGenBuffers(1, names, 0); vbo = names[0]; GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo);
            GLES30.glBufferData(GLES30.GL_ARRAY_BUFFER, 64, null, GLES30.GL_DYNAMIC_DRAW);
            GLES30.glEnableVertexAttribArray(0); GLES30.glVertexAttribPointer(0, 4, GLES30.GL_FLOAT, false, 16, 0);
            GLES30.glGetIntegerv(GLES30.GL_MAX_TEXTURE_SIZE, names, 0); maxTexture = names[0];
            program = candidate; candidate = 0;
        } finally {
            GLES30.glDeleteShader(vertex);
            if (fragment != 0) GLES30.glDeleteShader(fragment);
            if (candidate != 0) GLES30.glDeleteProgram(candidate);
        }
    }

    // Shared text/probe compile entry: GL-thread only, returns a validated shader or reports its driver log.
    static int shader(int type, String source) {
        int id = GLES30.glCreateShader(type);
        GLES30.glShaderSource(id, source); GLES30.glCompileShader(id);
        int[] status = new int[1]; GLES30.glGetShaderiv(id, GLES30.GL_COMPILE_STATUS, status, 0);
        if (status[0] == 0) {
            String error = GLES30.glGetShaderInfoLog(id); GLES30.glDeleteShader(id);
            throw new IllegalStateException("Road label shader: " + error);
        }
        return id;
    }

    // Purpose: forget names only after EGL destruction, or after the render thread has joined.
    // Contract: no GL calls; Android destroys the old context's resources. Constructor Paint survives.
    // Verification: both existing NativeGpuRenderer.abandon entry points reviewed.
    void abandon() { glyphs.clear(); wanted.clear(); occupied.clear(); fades.clear(); occlusion.abandon(); cacheBytes = 0; program = vao = vbo = 0; }

    private static final class Glyph {
        final int texture, width, height;
        final float left, top;
        Glyph(int texture, int width, int height, float left, float top) {
            this.texture = texture; this.width = width; this.height = height; this.left = left; this.top = top;
        }
        long bytes() { return (long) width * height * 4; }
    }

    private boolean project(NativeGpuRenderer.Scene scene, NativeGpuRenderer.Tile tile,
                            float x, float y, double distance, double cb, double sb, double cp, double sp,
                            float[] out) {
        return projectWorld(scene, tile.x + x * tile.span, tile.y + tile.span - y * tile.span,
                distance, cb, sb, cp, sp, out);
    }

    // Purpose: project incoming and retained outgoing anchors through the same current map camera.
    // Invocation: accepted tile label or fade-out placement; no old screen coordinates or tile ownership.
    // Contract: existing perspective/depth clipping and Y-down world coordinates; output is screen XY.
    // Visual: departing names keep moving with the map instead of freezing during the exit.
    // Verification: unchanged algebra/source review and host geometry checks; phone gestures unverified.
    private boolean projectWorld(NativeGpuRenderer.Scene scene, double x, double y,
                                 double distance, double cb, double sb, double cp, double sp, float[] out) {
        double flatX = (x - scene.x) * scene.unit;
        double flatY = -(y - scene.y) * scene.unit;
        double rx = cb * flatX - sb * flatY, ry = sb * flatX + cb * flatY;
        double depth = distance + ry * sp;
        if (depth <= 1e-3) return false;
        out[0] = (float) (width * 0.5 + rx * distance / depth);
        out[1] = (float) (height * 0.5 - ry * cp * distance / depth);
        return Float.isFinite(out[0]) && Float.isFinite(out[1]);
    }

}
