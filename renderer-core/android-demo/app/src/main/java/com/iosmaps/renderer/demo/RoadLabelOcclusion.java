package com.iosmaps.renderer.demo;

import android.opengl.GLES30;
import com.iosmaps.rea.flyover.FlyoverRules;
import java.lang.ref.WeakReference;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.HashMap;
import java.util.Map;

/**
 * Purpose: admit road labels using the scene's retained mesh depth and original antenna semantics.
 * Invocation: final GL label pass, after all mesh draws; caller restores its text program/VAO/VBO.
 * Contract: native default road gate is strictly above 15 degrees. A 5 m line strip starts at the
 * current map-plane anchor; a previously visible query adds a 1 m extension. First pending results
 * are withheld; subsequent pending results preserve prior visibility. Never wait for a GPU result.
 * Queries use the native owner's actual matrix, disable color/depth writes, then restore write masks.
 * Scene/depth revisions invalidate results; stable completed queries stop requesting extra frames.
 * Flyover probes use the existing map anchor plane; this does not add terrain-height attachment.
 * Visual: hidden roads fade out through RoadLabelFade; new visible roads fade in after query readiness.
 * Verification: source/native evidence and build checks; physical-phone presentation remains unverified.
 */
final class RoadLabelOcclusion {
    private static final class Probe {
        int id;
        long seen, issued = -1, tested = -1;
        boolean pending, visible;
    }
    private final Map<RoadLabelFade.Key, Probe> probes = new HashMap<>();
    private final int[] result = new int[1];
    private final FloatBuffer vertices = ByteBuffer.allocateDirect(36).order(ByteOrder.nativeOrder()).asFloatBuffer();
    private WeakReference<NativeGpuRenderer.Scene> previous = new WeakReference<>(null);
    private NativeGpuRenderer.Scene frameScene;
    private float[] matrix;
    private long frame, generation, depth = -1;
    private int width, height, program, vao, vbo, cameraUniform;
    private double threshold, antenna, extension;
    private boolean enabled, pending;
    // Probe buffer ring (Claude 2026-12-08, FrameDiag log 6d9ad2d: label-entry frames up to 59 ms with depth checks issued
    // per name). Each probe used to glBufferSubData the same 36-byte buffer right before its draw; rewriting a buffer an
    // earlier queued draw still reads can make the driver wait for the GPU (Arm Mali guide "efficiently updating dynamic
    // resources"; Mozilla bug 1598380 on Adreno). Now each probe writes its own 36-byte slot of a TESTAPP_LABEL_PROBE_SLOTS
    // (1024) slot buffer and draws from that slot; the buffer is orphaned only when all slots are used. Same vertices.
    // Hook TESTAPP_LABEL_PROBE_RING (1 on, 0 = old single slot).
    private int slots = 1, cursor;
    private boolean ring;

    // Purpose: invalidate completed depth evidence only when its camera/geometry/rules change.
    // Invocation: once per GL label frame. Contract: float radians on both sides preserve the exact
    // native strict boundary; no Scene is strongly retained after endFrame. Verification: boundary check.
    void beginFrame(NativeGpuRenderer.Scene scene, float[] camera, long depthVersion, int w, int h) {
        double t = FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_OCCLUSION_DEG", 15d);
        double a = Math.max(0d, FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_ANTENNA_M", 5d));
        double e = Math.max(0d, FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_ANTENNA_EXTENSION_M", 1d));
        if (previous.get() != scene || depth != depthVersion || width != w || height != h
                || threshold != t || antenna != a || extension != e) {
            generation++; previous = new WeakReference<>(scene);
        }
        depth = depthVersion; width = w; height = h; threshold = t; antenna = a; extension = e;
        enabled = scene.pitch > (float) Math.toRadians(t);
        frameScene = scene; matrix = camera; frame++; pending = false;
        ring = FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_PROBE_RING", 1d) >= 0.5;
    }

    // Purpose: sample prior visibility while a depth query completes without blocking.
    // Invocation: a projected, unclipped layout candidate. Contract: bypass sets native visible state;
    // it invalidates GPU evidence separately, preserving visibility when the gate is enabled again.
    // Visual: threshold crossings keep existing labels steady. Verification: native staging/source review.
    boolean visible(String text, double x, double y, double pixelsPerMetre) {
        RoadLabelFade.Key key = new RoadLabelFade.Key(text, x, y);
        Probe probe = probes.get(key);
        if (probe == null) {
            probe = new Probe(); probes.put(key, probe);
        }
        probe.seen = frame;
        if (!enabled) {
            if (probe.id != 0) { result[0] = probe.id; GLES30.glDeleteQueries(1, result, 0); probe.id = 0; }
            probe.pending = false; probe.tested = -1; probe.visible = true;
            return true;
        }
        initialize();
        if (probe.id == 0) { GLES30.glGenQueries(1, result, 0); probe.id = result[0]; }
        if (probe.pending) {
            GLES30.glGetQueryObjectuiv(probe.id, GLES30.GL_QUERY_RESULT_AVAILABLE, result, 0);
            if (result[0] != 0) {
                GLES30.glGetQueryObjectuiv(probe.id, GLES30.GL_QUERY_RESULT, result, 0);
                if (probe.issued == generation) probe.visible = result[0] != 0;
                probe.tested = probe.issued; probe.pending = false;
            }
        }
        if (!probe.pending && probe.tested != generation) {
            float px = (float) ((x - frameScene.x) * frameScene.unit);
            float py = (float) (-(y - frameScene.y) * frameScene.unit);
            vertices.clear(); vertices.put(px).put(py).put(0f);
            vertices.put(px).put(py).put((float) (antenna * pixelsPerMetre));
            if (probe.visible) vertices.put(px).put(py).put((float) ((antenna + extension) * pixelsPerMetre));
            vertices.flip();
            GLES30.glUseProgram(program); GLES30.glBindVertexArray(vao);
            GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo);
            GLES30.glUniformMatrix4fv(cameraUniform, 1, false, matrix, 0);
            int slot = 0;
            if (ring && slots > 1) {
                if (cursor >= slots) { GLES30.glBufferData(GLES30.GL_ARRAY_BUFFER, 36 * slots, null, GLES30.GL_DYNAMIC_DRAW); cursor = 0; }
                slot = cursor++;
            }
            GLES30.glBufferSubData(GLES30.GL_ARRAY_BUFFER, slot * 36, vertices.remaining() * 4, vertices);
            GLES30.glColorMask(false, false, false, false); GLES30.glDepthMask(false);
            GLES30.glEnable(GLES30.GL_DEPTH_TEST); GLES30.glDepthFunc(GLES30.GL_LESS);
            try {
                GLES30.glBeginQuery(GLES30.GL_ANY_SAMPLES_PASSED, probe.id);
                GLES30.glDrawArrays(GLES30.GL_LINE_STRIP, slot * 3, probe.visible ? 3 : 2);
                GLES30.glEndQuery(GLES30.GL_ANY_SAMPLES_PASSED);
            } finally {
                GLES30.glColorMask(true, true, true, true); GLES30.glDepthMask(true);
                GLES30.glDisable(GLES30.GL_DEPTH_TEST);
            }
            probe.issued = generation; probe.pending = true;
        }
        pending |= probe.pending;
        return probe.visible;
    }

    // Purpose: bound query resources to current candidates; fading placements are owned by RoadLabelFade.
    // Contract: GL-thread deletion after full candidate traversal; pending GPU deletion is driver-owned.
    // Verification: lifecycle/source review; true schedules only outstanding result consumption.
    boolean endFrame() {
        var entries = probes.values().iterator();
        while (entries.hasNext()) {
            Probe probe = entries.next();
            if (probe.seen == frame) continue;
            if (probe.id != 0) { result[0] = probe.id; GLES30.glDeleteQueries(1, result, 0); }
            entries.remove();
        }
        frameScene = null; matrix = null; // retain no decoded scene through this GPU-only cache
        return pending;
    }

    // Purpose: one context-local line shader/VAO/VBO; invoked lazily by the first enabled query.
    // Contract: reuse MapRoadLabels shader validation; link errors reach the existing uploader.
    // Verification: exact shader compilation is included in host depth checks.
    private void initialize() {
        if (program != 0) return;
        int vertex = MapRoadLabels.shader(GLES30.GL_VERTEX_SHADER,
                "#version 300 es\nlayout(location=0) in vec3 position; uniform mat4 camera; void main(){gl_Position=camera*vec4(position,1.0);}");
        int fragment = 0, candidate = 0;
        try {
            fragment = MapRoadLabels.shader(GLES30.GL_FRAGMENT_SHADER,
                    "#version 300 es\nprecision mediump float; out vec4 color; void main(){color=vec4(0.0);}");
            candidate = GLES30.glCreateProgram(); GLES30.glAttachShader(candidate, vertex);
            GLES30.glAttachShader(candidate, fragment); GLES30.glLinkProgram(candidate);
            GLES30.glGetProgramiv(candidate, GLES30.GL_LINK_STATUS, result, 0);
            if (result[0] == 0) throw new IllegalStateException("Label depth link: " + GLES30.glGetProgramInfoLog(candidate));
            cameraUniform = GLES30.glGetUniformLocation(candidate, "camera");
            if (cameraUniform < 0) throw new IllegalStateException("Missing label depth camera");
            GLES30.glGenVertexArrays(1, result, 0); vao = result[0]; GLES30.glBindVertexArray(vao);
            GLES30.glGenBuffers(1, result, 0); vbo = result[0]; GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo);
            slots = (int) Math.max(1, Math.min(65536, FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_PROBE_SLOTS", 1024d))); cursor = 0;
            GLES30.glBufferData(GLES30.GL_ARRAY_BUFFER, 36 * slots, null, GLES30.GL_DYNAMIC_DRAW);
            GLES30.glEnableVertexAttribArray(0); GLES30.glVertexAttribPointer(0, 3, GLES30.GL_FLOAT, false, 12, 0);
            program = candidate; candidate = 0;
        } finally {
            GLES30.glDeleteShader(vertex);
            if (fragment != 0) GLES30.glDeleteShader(fragment);
            if (candidate != 0) GLES30.glDeleteProgram(candidate);
        }
    }

    boolean isEmpty() { return probes.isEmpty(); }
    // Invocation: only after context loss/join; old GL names belong to the destroyed context.
    void abandon() {
        probes.clear(); previous.clear(); frameScene = null; matrix = null;
        program = vao = vbo = 0; generation++; pending = false; slots = 1; cursor = 0;
    }
}
