package com.iosmaps.renderer.demo;

import android.opengl.GLES30;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;

/**
 * GlassBlurPass — the frosted glass under the round nav buttons (Overview, Audio, Recenter, Compass).
 * iOS 26 Liquid Glass: the map behind a round button is blurred, and the button's translucent white sits on top
 * (user 2026-12-05 on the iOS capture: "see-through with shadow" + "and blur").
 *
 * Why it lives in the map renderer: the map is a GLSurfaceView, so Android Views above it cannot read or blur its
 * pixels. Instead the renderer blurs the area under each button at the very end of every map frame (after the road
 * names) and draws it back, masked to the button's circle. The View then draws its translucent white over it.
 *
 * Per region: resolve-blit the surface pixels into a surface-size texture (the map surface can be 4x MSAA; GLES 3.0
 * glBlitFramebuffer from a multisampled source needs identical source/destination bounds), downsample by D,
 * 5-tap linear-sampled Gaussian horizontally then vertically, then draw back circle-masked with the button's alpha.
 * Regions: IosNavView -> NativeMapView.setGlassRegions, map-view pixels, top-left origin: [x, y, w, h, alpha, cornerRadius]
 * per glass surface (round buttons = radius w/2; top sign and bottom card = their rounded-rect corners, user 2026-12-05
 * "blur behind top and bottom too").
 * Live hooks: NAV_BUTTON_BLUR (1 on, 0 off), NAV_BUTTON_BLUR_DP (blur size, 12; STAND-IN, iOS glass radius not read).
 * Failure is never silent: a GL error or incomplete framebuffer turns the pass off and logs "glass pass off: ..." once
 * (DiagLog, auto-uploaded); the buttons then stay tinted-only. The first good frame logs "glass pass on ...".
 * All GL state touched here is saved and restored, so the native map passes see exactly what they left.
 * Status: compile-only; phone UNVERIFIED.
 */
final class GlassBlurPass {
    private static volatile boolean iosLook;
    private volatile float[] regions = new float[0];
    private boolean disabled, loggedOk, ready;
    private static final int STRIDE = 6;   // x, y, w, h, alpha, corner radius
    private int prog, aPos, uDst, uSrc, uTex, uMode, uStep, uAlpha, uSize, uRadius, uSat, vao, vbo;
    private int resolveTex, resolveFbo, resolveW, resolveH;
    private final int[] smallTex = new int[2], smallFbo = new int[2];
    private int capW, capH;
    private final int[] iv = new int[4];
    private final boolean[] bv = new boolean[4];

    void setRegions(float[] r) { regions = r; }

    /** Purpose: publish the Map-card preference without GL-thread SharedPreferences access.
     * Invocation: IosNavView construction, demo/live entry and glass refresh/toggle. Contract: app-wide glass
     * choice, volatile visibility; draw separately reads the live override each frame so it cannot latch on.
     * Verification: source/javac only; phone/GPU unexercised. */
    static void setIosLook(boolean on) { iosLook = on; }

    /** New EGL context: every GL name of the old one is gone. */
    void contextLost() {
        ready = false; prog = 0; vao = vbo = 0; resolveTex = resolveFbo = 0; resolveW = resolveH = 0;
        smallTex[0] = smallTex[1] = smallFbo[0] = smallFbo[1] = 0; capW = capH = 0;
    }

    /** GL thread, end of the map frame. width/height = surface pixels. */
    void draw(int width, int height, float density) {
        float[] r = regions;
        if (disabled || r.length < STRIDE) return;
        com.iosmaps.rea.flyover.FlyoverRules rules = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        if (rules.dbl("NAV_BUTTON_BLUR", 1d) <= 0d) return;
        float blurPx = (float) rules.dbl("NAV_BUTTON_BLUR_DP", 12d) * density;
        // Purpose/Visual: classic unboosted backdrop (1.0), or iOS Glass's vibrant map colours (default 1.6).
        // Invocation: once per GL frame. Contract: saved preference OR live NAV_GLASS_IOS_LOOK (default off);
        // NAV_GLASS_SATURATION affects only iOS final composite RGB, before premultiplication;
        // blur kernels and state restoration stay unchanged. Verification: javac/source; GPU output unexercised.
        boolean useIosLook = rules.dbl("NAV_GLASS_IOS_LOOK", 0d) > 0d || iosLook;
        float saturation = useIosLook ? (float) rules.dbl("NAV_GLASS_SATURATION", 1.6d) : 1f;
        if (blurPx < 1f) return;
        int d = Math.max(2, Math.round(blurPx / 3f));   // downsample factor; 5-tap Gaussian ~ +-4 texels after it
        int pad = 6 * d;                                  // grab margin so the circle never samples the cut edge
        while (GLES30.glGetError() != GLES30.GL_NO_ERROR) { /* errors left by earlier passes are not ours */ }
        long t0 = System.nanoTime();
        // ---- save state ----
        GLES30.glGetIntegerv(GLES30.GL_CURRENT_PROGRAM, iv, 0); int sProg = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_VIEWPORT, iv, 0); int sVx = iv[0], sVy = iv[1], sVw = iv[2], sVh = iv[3];
        GLES30.glGetIntegerv(GLES30.GL_DRAW_FRAMEBUFFER_BINDING, iv, 0); int sDraw = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_READ_FRAMEBUFFER_BINDING, iv, 0); int sRead = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_VERTEX_ARRAY_BINDING, iv, 0); int sVao = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_ARRAY_BUFFER_BINDING, iv, 0); int sVbo = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_ACTIVE_TEXTURE, iv, 0); int sActive = iv[0];
        GLES30.glActiveTexture(GLES30.GL_TEXTURE0);
        GLES30.glGetIntegerv(GLES30.GL_TEXTURE_BINDING_2D, iv, 0); int sTex = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_BLEND_SRC_RGB, iv, 0); int sSrcRgb = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_BLEND_DST_RGB, iv, 0); int sDstRgb = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_BLEND_SRC_ALPHA, iv, 0); int sSrcA = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_BLEND_DST_ALPHA, iv, 0); int sDstA = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_BLEND_EQUATION_RGB, iv, 0); int sEqRgb = iv[0];
        GLES30.glGetIntegerv(GLES30.GL_BLEND_EQUATION_ALPHA, iv, 0); int sEqA = iv[0];
        GLES30.glGetBooleanv(GLES30.GL_COLOR_WRITEMASK, bv, 0);
        boolean sMr = bv[0], sMg = bv[1], sMb = bv[2], sMa = bv[3];
        boolean sBlend = GLES30.glIsEnabled(GLES30.GL_BLEND), sDepth = GLES30.glIsEnabled(GLES30.GL_DEPTH_TEST),
                sStencil = GLES30.glIsEnabled(GLES30.GL_STENCIL_TEST), sScissor = GLES30.glIsEnabled(GLES30.GL_SCISSOR_TEST),
                sCull = GLES30.glIsEnabled(GLES30.GL_CULL_FACE);
        String error = null;
        int n = 0;
        try {
            if (!ready) error = init();
            if (error == null) error = ensureTargets(width, height, r, pad, d);
            if (error == null) {
                GLES30.glDisable(GLES30.GL_DEPTH_TEST); GLES30.glDisable(GLES30.GL_STENCIL_TEST);
                GLES30.glDisable(GLES30.GL_SCISSOR_TEST); GLES30.glDisable(GLES30.GL_CULL_FACE);
                GLES30.glColorMask(true, true, true, true);
                GLES30.glUseProgram(prog);
                GLES30.glBindVertexArray(vao);
                GLES30.glUniform1i(uTex, 0);
                GLES30.glUniform1f(uSat, saturation);
                for (int i = 0; i + STRIDE - 1 < r.length; i += STRIDE) {
                    float x = r[i], y = r[i + 1], w = r[i + 2], h = r[i + 3], alpha = r[i + 4];
                    float radius = Math.max(0f, Math.min(r[i + 5], Math.min(w, h) / 2f));
                    if (w <= 0 || h <= 0 || alpha <= 0.01f) continue;
                    // grab rect in GL pixels (bottom-left origin), clamped to the surface
                    int x0 = Math.max(0, (int) Math.floor(x - pad)), x1 = Math.min(width, (int) Math.ceil(x + w + pad));
                    int y0 = Math.max(0, (int) Math.floor(height - (y + h) - pad)), y1 = Math.min(height, (int) Math.ceil(height - y + pad));
                    if (x1 - x0 < 2 || y1 - y0 < 2) continue;
                    int sw = Math.min(capW, (x1 - x0 + d - 1) / d), sh = Math.min(capH, (y1 - y0 + d - 1) / d);
                    // 1. resolve the surface pixels (same bounds on both sides: legal for MSAA sources)
                    GLES30.glBindFramebuffer(GLES30.GL_READ_FRAMEBUFFER, 0);
                    GLES30.glBindFramebuffer(GLES30.GL_DRAW_FRAMEBUFFER, resolveFbo);
                    GLES30.glBlitFramebuffer(x0, y0, x1, y1, x0, y0, x1, y1, GLES30.GL_COLOR_BUFFER_BIT, GLES30.GL_NEAREST);
                    GLES30.glDisable(GLES30.GL_BLEND);
                    // 2. downsample into small[0]
                    pass(smallFbo[0], sw, sh, resolveTex, 0, -1, -1, 1, 1,
                            x0 / (float) resolveW, y0 / (float) resolveH, x1 / (float) resolveW, y1 / (float) resolveH, 0, 0);
                    float su = sw / (float) capW, sv = sh / (float) capH;
                    // 3. horizontal blur small[0] -> small[1], 4. vertical blur small[1] -> small[0]
                    pass(smallFbo[1], sw, sh, smallTex[0], 1, -1, -1, 1, 1, 0, 0, su, sv, 1f / capW, 0);
                    pass(smallFbo[0], sw, sh, smallTex[1], 1, -1, -1, 1, 1, 0, 0, su, sv, 0, 1f / capH);
                    // 5. draw the blurred map back under the button, masked to its circle
                    GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, 0);
                    GLES30.glViewport(0, 0, width, height);
                    GLES30.glEnable(GLES30.GL_BLEND);
                    GLES30.glBlendEquationSeparate(GLES30.GL_FUNC_ADD, GLES30.GL_FUNC_ADD);
                    GLES30.glBlendFuncSeparate(GLES30.GL_ONE, GLES30.GL_ONE_MINUS_SRC_ALPHA, GLES30.GL_ZERO, GLES30.GL_ONE);
                    float bx0 = x, bx1 = x + w, by0 = height - (y + h), by1 = height - y;   // button in GL pixels
                    GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, smallTex[0]);
                    GLES30.glUniform1i(uMode, 2);
                    GLES30.glUniform1f(uAlpha, Math.min(1f, alpha));
                    GLES30.glUniform2f(uSize, w, h);
                    GLES30.glUniform1f(uRadius, radius);
                    GLES30.glUniform4f(uDst, bx0 / width * 2 - 1, by0 / height * 2 - 1, bx1 / width * 2 - 1, by1 / height * 2 - 1);
                    GLES30.glUniform4f(uSrc, (bx0 - x0) / d / capW, (by0 - y0) / d / capH, (bx1 - x0) / d / capW, (by1 - y0) / d / capH);
                    GLES30.glDrawArrays(GLES30.GL_TRIANGLE_STRIP, 0, 4);
                    n++;
                }
                int e = GLES30.glGetError();
                if (e != GLES30.GL_NO_ERROR) error = "GL error 0x" + Integer.toHexString(e);
            }
        } catch (RuntimeException ex) {
            error = ex.toString();
        } finally {
            // ---- restore state ----
            GLES30.glBindFramebuffer(GLES30.GL_READ_FRAMEBUFFER, sRead);
            GLES30.glBindFramebuffer(GLES30.GL_DRAW_FRAMEBUFFER, sDraw);
            GLES30.glViewport(sVx, sVy, sVw, sVh);
            GLES30.glUseProgram(sProg);
            GLES30.glBindVertexArray(sVao);
            GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, sVbo);
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, sTex);
            GLES30.glActiveTexture(sActive);
            GLES30.glBlendEquationSeparate(sEqRgb, sEqA);
            GLES30.glBlendFuncSeparate(sSrcRgb, sDstRgb, sSrcA, sDstA);
            GLES30.glColorMask(sMr, sMg, sMb, sMa);
            set(GLES30.GL_BLEND, sBlend); set(GLES30.GL_DEPTH_TEST, sDepth); set(GLES30.GL_STENCIL_TEST, sStencil);
            set(GLES30.GL_SCISSOR_TEST, sScissor); set(GLES30.GL_CULL_FACE, sCull);
        }
        if (error != null) {
            disabled = true;
            DiagLog.log("glass pass off: " + error + " (buttons stay tinted only)");
        } else if (!loggedOk && n > 0) {
            loggedOk = true;
            DiagLog.log(String.format(java.util.Locale.US, "glass pass on regions=%d blurPx=%.0f D=%d firstFrameMs=%.2f",
                    n, blurPx, d, (System.nanoTime() - t0) / 1e6));
        }
    }

    private static void set(int cap, boolean on) { if (on) GLES30.glEnable(cap); else GLES30.glDisable(cap); }

    /** One full-target quad into fbo (viewport sw x sh) sampling tex; mode 0 copy, 1 blur along (stepX, stepY). */
    private void pass(int fbo, int sw, int sh, int tex, int mode, float dx0, float dy0, float dx1, float dy1,
                      float u0, float v0, float u1, float v1, float stepX, float stepY) {
        GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, fbo);
        GLES30.glViewport(0, 0, sw, sh);
        GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, tex);
        GLES30.glUniform1i(uMode, mode);
        GLES30.glUniform2f(uStep, stepX, stepY);
        GLES30.glUniform4f(uDst, dx0, dy0, dx1, dy1);
        GLES30.glUniform4f(uSrc, u0, v0, u1, v1);
        GLES30.glDrawArrays(GLES30.GL_TRIANGLE_STRIP, 0, 4);
    }

    private static final String VS = "#version 300 es\n"
            + "in vec2 aPos;\nuniform vec4 uDst;\nuniform vec4 uSrc;\nout vec2 vUv;\nout vec2 vLocal;\n"
            + "void main(){ vLocal = aPos; vUv = mix(uSrc.xy, uSrc.zw, aPos);"
            + " gl_Position = vec4(mix(uDst.xy, uDst.zw, aPos), 0.0, 1.0); }\n";
    // mode 0: copy; 1: 5-tap linear-sampled Gaussian (9-tap weights) along uStep; 2: rounded-rect mask (SDF), premultiplied
    private static final String FS = "#version 300 es\nprecision mediump float;\n"
            + "uniform sampler2D uTex;\nuniform int uMode;\nuniform vec2 uStep;\nuniform float uAlpha;\nuniform vec2 uSize;\nuniform float uRadius;\nuniform float uSat;\n"
            + "in vec2 vUv;\nin vec2 vLocal;\nout vec4 o;\n"
            + "void main(){\n"
            + " if (uMode == 0) { o = texture(uTex, vUv); return; }\n"
            + " if (uMode == 1) {\n"
            + "  o = texture(uTex, vUv) * 0.2270270270"
            + "   + (texture(uTex, vUv + uStep * 1.3846153846) + texture(uTex, vUv - uStep * 1.3846153846)) * 0.3162162162"
            + "   + (texture(uTex, vUv + uStep * 3.2307692308) + texture(uTex, vUv - uStep * 3.2307692308)) * 0.0702702703;\n"
            + "  return; }\n"
            + " vec2 q = abs((vLocal - 0.5) * uSize) - (uSize * 0.5 - uRadius);\n"
            + " float dist = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - uRadius;\n"
            + " float a = clamp(0.5 - dist, 0.0, 1.0) * uAlpha;\n"
            + " vec3 rgb = texture(uTex, vUv).rgb;\n"
            + " rgb = mix(vec3(dot(rgb, vec3(0.2126,0.7152,0.0722))), rgb, uSat);\n"
            + " o = vec4(rgb * a, a);\n"
            + "}\n";

    private String init() {
        int vs = shader(GLES30.GL_VERTEX_SHADER, VS), fs = shader(GLES30.GL_FRAGMENT_SHADER, FS);
        if (vs == 0 || fs == 0) return "shader compile failed";
        prog = GLES30.glCreateProgram();
        GLES30.glAttachShader(prog, vs); GLES30.glAttachShader(prog, fs);
        GLES30.glLinkProgram(prog);
        GLES30.glGetProgramiv(prog, GLES30.GL_LINK_STATUS, iv, 0);
        GLES30.glDeleteShader(vs); GLES30.glDeleteShader(fs);
        if (iv[0] == 0) return "link failed: " + GLES30.glGetProgramInfoLog(prog);
        aPos = GLES30.glGetAttribLocation(prog, "aPos");
        uDst = GLES30.glGetUniformLocation(prog, "uDst"); uSrc = GLES30.glGetUniformLocation(prog, "uSrc");
        uTex = GLES30.glGetUniformLocation(prog, "uTex"); uMode = GLES30.glGetUniformLocation(prog, "uMode");
        uStep = GLES30.glGetUniformLocation(prog, "uStep"); uAlpha = GLES30.glGetUniformLocation(prog, "uAlpha");
        uSize = GLES30.glGetUniformLocation(prog, "uSize"); uRadius = GLES30.glGetUniformLocation(prog, "uRadius");
        uSat = GLES30.glGetUniformLocation(prog, "uSat");
        FloatBuffer quad = ByteBuffer.allocateDirect(8 * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
        quad.put(new float[]{0, 0, 1, 0, 0, 1, 1, 1}).position(0);
        GLES30.glGenVertexArrays(1, iv, 0); vao = iv[0];
        GLES30.glGenBuffers(1, iv, 0); vbo = iv[0];
        GLES30.glBindVertexArray(vao);
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo);
        GLES30.glBufferData(GLES30.GL_ARRAY_BUFFER, 8 * 4, quad, GLES30.GL_STATIC_DRAW);
        GLES30.glEnableVertexAttribArray(aPos);
        GLES30.glVertexAttribPointer(aPos, 2, GLES30.GL_FLOAT, false, 0, 0);
        ready = true;
        return null;
    }

    private static int shader(int type, String src) {
        int s = GLES30.glCreateShader(type);
        GLES30.glShaderSource(s, src);
        GLES30.glCompileShader(s);
        int[] ok = new int[1];
        GLES30.glGetShaderiv(s, GLES30.GL_COMPILE_STATUS, ok, 0);
        if (ok[0] == 0) { DiagLog.log("glass shader: " + GLES30.glGetShaderInfoLog(s)); GLES30.glDeleteShader(s); return 0; }
        return s;
    }

    /** Surface-size resolve target + two small blur targets big enough for the largest grab rect. */
    private String ensureTargets(int width, int height, float[] r, int pad, int d) {
        if (resolveW != width || resolveH != height) {
            if (resolveTex == 0) { GLES30.glGenTextures(1, iv, 0); resolveTex = iv[0]; GLES30.glGenFramebuffers(1, iv, 0); resolveFbo = iv[0]; }
            String e = target(resolveTex, resolveFbo, width, height);
            if (e != null) return "resolve target " + e;
            resolveW = width; resolveH = height;
        }
        int needW = 0, needH = 0;
        for (int i = 0; i + STRIDE - 1 < r.length; i += STRIDE) {
            needW = Math.max(needW, ((int) Math.ceil(r[i + 2]) + 2 * pad + 2 + d - 1) / d);
            needH = Math.max(needH, ((int) Math.ceil(r[i + 3]) + 2 * pad + 2 + d - 1) / d);
        }
        if (needW > capW || needH > capH) {
            int w = Math.max(needW, capW), h = Math.max(needH, capH);
            for (int k = 0; k < 2; k++) {
                if (smallTex[k] == 0) { GLES30.glGenTextures(1, iv, 0); smallTex[k] = iv[0]; GLES30.glGenFramebuffers(1, iv, 0); smallFbo[k] = iv[0]; }
                String e = target(smallTex[k], smallFbo[k], w, h);
                if (e != null) return "blur target " + e;
            }
            capW = w; capH = h;
        }
        return null;
    }

    private String target(int tex, int fbo, int w, int h) {
        GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, tex);
        GLES30.glTexImage2D(GLES30.GL_TEXTURE_2D, 0, GLES30.GL_RGBA8, w, h, 0, GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, null);
        GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MIN_FILTER, GLES30.GL_LINEAR);
        GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MAG_FILTER, GLES30.GL_LINEAR);
        GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_S, GLES30.GL_CLAMP_TO_EDGE);
        GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_T, GLES30.GL_CLAMP_TO_EDGE);
        GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, fbo);
        GLES30.glFramebufferTexture2D(GLES30.GL_FRAMEBUFFER, GLES30.GL_COLOR_ATTACHMENT0, GLES30.GL_TEXTURE_2D, tex, 0);
        int status = GLES30.glCheckFramebufferStatus(GLES30.GL_FRAMEBUFFER);
        return status == GLES30.GL_FRAMEBUFFER_COMPLETE ? null : "incomplete 0x" + Integer.toHexString(status);
    }
}
