package com.iosmaps.renderer.demo;

import android.opengl.GLES30;

/**
 * FrameDiag (Claude 2026-12-08, user: "theorize every single thing that could be even beyond the names and then build one
 * test build that covers everything"). DEBUG-only frame-drop instruments; nothing here changes what is drawn.
 *
 * WHY: in the b8f4b66 phone session 41% of slow-frame time (2.26 of 5.40 s) was outside every existing timer, frames with no
 * tiles still took 15-21 ms, GL frames never went above ~64/s, the UI-thread camera refresh reached 26 ms, and the Java heap
 * swung 100 -> 420 MB. Each instrument below answers one theory:
 *  GL thread  - per-phase wall time of the whole callback (begin, hold/prepare, outgoing, fade layer, tiles, detail, buildings,
 *               pending-3D, Flyover, composite, labels, retire, nav, glass, rest); GL-thread CPU time vs wall time (blocked or
 *               pre-empted vs busy); wait from "asked to draw" to callback start (eglSwapBuffers + buffer queue + wake-up);
 *               callback interval; scene age (camera publish -> draw) and new vs repeated scenes.
 *  GPU        - GL_EXT_disjoint_timer_query time of each frame (non-blocking ring of 6 queries); "slowGpu" ties it to slow frames.
 *  UI thread  - Choreographer vsync gaps while the map is touched/animating, and a split of each slow camera refresh.
 *  System     - once a second: GC count/time (incl. blocking GC), Java/native heap, thermal status, display refresh rate,
 *               CPU clock per core, and the 6 busiest threads of this process (who competes with the GL thread).
 * Lines: slowPhase / slowGpu (per slow frame, same cap as slowFrame), frameDiag (GL, 1/s), uiDiag + slowUi (UI), sysDiag (1/s),
 * displayModes (once). Hooks: TESTAPP_FRAME_DIAG (1 on, 0 off), TESTAPP_GPU_TIMER (1/0), TESTAPP_SYS_DIAG_MS (1000, 0 off),
 * TESTAPP_SLOW_UI_MS (8). GL safety: the native begin() treats any GL error as fatal, so the timer query is only issued right
 * after begin() (error state clean) and checked with glGetError at once; any error turns the GPU timer off for the session.
 * Removal: temporary, like DiagLog (debugging-mode Phase 3).
 */
final class FrameDiag {
    private FrameDiag() { }
    private static double key(String k, double d) { return com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl(k, d); }

    // ------------------------------------------------------------------ GL thread (all fields GL-thread only unless volatile)
    static final int BEGIN = 0, REL3D = 1, HOLD = 2, OUT = 3, FADE = 4, TILES = 5, DETAIL = 6, BLDG = 7, PEND = 8, FLY = 9,
            COMP = 10, LABEL = 11, RETIRE = 12, NAV = 13, GLASS = 14, REST = 15;
    private static final String[] NAMES = {"begin", "rel3d", "hold", "out", "fade", "tiles", "detail", "bldg", "pend3d", "fly",
            "comp", "label", "retire", "nav", "glass", "rest"};
    private static final long[] ph = new long[16];
    private static boolean active;
    private static long fid, lapNs, startNs, cpuStart, prevEndNs, prevStartNs, cpuNs, waitNs, intervalNs, reqLatNs, sceneAgeNs;
    private static boolean newScene;
    private static Object lastScene;
    private static final java.util.concurrent.atomic.AtomicLong pendingRequest = new java.util.concurrent.atomic.AtomicLong();
    static volatile long submitNs;
    static volatile long glFrames;   // read by the sampler to skip idle seconds

    /** Any thread: requestRender() was called (first call since the last frame start is kept). */
    static void requested() { pendingRequest.compareAndSet(0L, System.nanoTime()); }
    /** UI thread: a new camera Scene was published. */
    static void submitted() { submitNs = System.nanoTime(); }

    /** GL thread, first thing in the callback. */
    static void frameStart(Object scene) {
        active = key("TESTAPP_FRAME_DIAG", 1d) >= 0.5;
        if (!active) return;
        long now = System.nanoTime();
        java.util.Arrays.fill(ph, 0L);
        fid++; lapNs = now; startNs = now;
        long cpu = android.os.Debug.threadCpuTimeNanos(); cpuStart = cpu;
        long req = pendingRequest.getAndSet(0L);
        reqLatNs = req > 0 ? now - req : -1;
        // time from "able and asked to draw" to this callback: eglSwapBuffers of the last frame + buffer queue + thread wake-up
        waitNs = prevEndNs == 0 ? -1 : now - Math.max(prevEndNs, req > 0 ? req : prevEndNs);
        intervalNs = prevStartNs == 0 ? -1 : now - prevStartNs;
        prevStartNs = now;
        newScene = scene != lastScene; lastScene = scene;
        long sub = submitNs;
        sceneAgeNs = sub == 0 ? -1 : now - sub;
        secFrames++; if (newScene) secNewScenes++;
        if (waitNs >= 0) { secWaitSum += waitNs; secWaitMax = Math.max(secWaitMax, waitNs); }
        // continuous drawing only (a request was already pending when the last frame ended): pacing histogram
        if (intervalNs > 0 && req > 0 && req <= prevEndNs) {
            double ms = intervalNs / 1e6;
            if (ms <= 9.5) secI8++; else if (ms <= 17.5) secI16++; else if (ms <= 34) secI33++; else secIBig++;
        }
        if (sceneAgeNs > secAgeMax && newScene) secAgeMax = sceneAgeNs;
    }

    /** GL thread: everything since the previous lap belongs to {@code slot}. */
    static void lap(int slot) {
        if (!active) return;
        long now = System.nanoTime();
        ph[slot] += now - lapNs; lapNs = now;
    }

    /** GL thread, last thing in the callback (after gpuEnd). */
    static void frameEnd() {
        if (!active) return;
        long now = System.nanoTime();
        ph[REST] += now - lapNs; lapNs = now;
        long cpu = android.os.Debug.threadCpuTimeNanos();
        cpuNs = cpu >= 0 && cpuStart >= 0 ? cpu - cpuStart : -1;
        long wall = now - startNs;
        secWall += wall; if (cpuNs >= 0) secCpu += cpuNs;
        prevEndNs = now;
        glFrames++;
        if (now - secStart >= 1_000_000_000L) {
            if (secStart != 0) DiagLog.log(String.format(java.util.Locale.US,
                    "frameDiag frames=%d newScenes=%d int<=9.5ms=%d int<=17.5=%d int<=34=%d int>34=%d waitAvgMs=%.2f waitMaxMs=%.2f"
                    + " cpuPctOfWall=%.0f sceneAgeMaxMs=%.1f gpuN=%d gpuAvgMs=%.2f gpuMaxMs=%.2f gpu>8ms=%d gpu>16ms=%d gpuDisjoint=%d gpuSkipped=%d gpu=%s",
                    secFrames, secNewScenes, secI8, secI16, secI33, secIBig, secFrames == 0 ? 0 : secWaitSum / 1e6 / secFrames, secWaitMax / 1e6,
                    secWall == 0 ? 0 : 100.0 * secCpu / secWall, secAgeMax / 1e6, gN, gN == 0 ? 0 : gSum / 1e6 / gN, gMax / 1e6, g8, g16,
                    gDisjoint, gSkipped, gpuState > 0 ? "on" : gpuState < 0 ? "off" : "?"));
            secStart = now; secFrames = secNewScenes = secI8 = secI16 = secI33 = secIBig = 0;
            secWaitSum = secWaitMax = secWall = secCpu = secAgeMax = 0;
            gN = gSum = gMax = g8 = g16 = gDisjoint = gSkipped = 0;
        }
    }
    private static long secStart, secFrames, secNewScenes, secI8, secI16, secI33, secIBig, secWaitSum, secWaitMax, secWall, secCpu, secAgeMax;

    /** GL thread: the phase split of the frame just ended, logged by NativeGpuRenderer.slowFrame for the same frame. */
    static String slowLine(long rendererFrame) {
        if (!active) return null;
        StringBuilder b = new StringBuilder(360).append("slowPhase f=").append(rendererFrame).append(" fid=").append(fid);
        for (int i = 0; i < NAMES.length; i++) b.append(' ').append(NAMES[i]).append("Us=").append(ph[i] / 1000);
        b.append(" cpuUs=").append(cpuNs < 0 ? -1 : cpuNs / 1000).append(" waitUs=").append(waitNs < 0 ? -1 : waitNs / 1000)
                .append(" intUs=").append(intervalNs < 0 ? -1 : intervalNs / 1000).append(" reqLatUs=").append(reqLatNs < 0 ? -1 : reqLatNs / 1000)
                .append(" sceneAgeUs=").append(sceneAgeNs < 0 ? -1 : sceneAgeNs / 1000).append(" newScene=").append(newScene ? 1 : 0)
                .append(" gpuLastUs=").append(gLast / 1000).append(" gpuLastFid=").append(gLastFid);
        slowFids[slowNext] = fid; slowNext = (slowNext + 1) % slowFids.length;
        return b.toString();
    }
    private static final long[] slowFids = new long[16];
    private static int slowNext;

    // ------------------------------------------------------------------ GPU timer (GL_EXT_disjoint_timer_query)
    private static final int TIME_ELAPSED = 0x88BF, GPU_DISJOINT = 0x8FBB, RING = 6;
    private static int gpuState;   // 0 = not probed, 1 = on, -1 = off for this context
    private static int[] q;
    private static final long[] qFid = new long[RING];
    private static final boolean[] qBusy = new boolean[RING];
    private static int qNext;
    private static boolean qActive;
    private static final int[] tmp = new int[1];
    private static long gN, gSum, gMax, g8, g16, gDisjoint, gSkipped, gLast, gLastFid;

    /** GL thread, immediately after the native begin() (which has just checked and cleared the GL error state). */
    static void gpuBegin() {
        if (!active || gpuState < 0 || qActive || key("TESTAPP_GPU_TIMER", 1d) < 0.5) return;
        if (gpuState == 0) {
            String ext = GLES30.glGetString(GLES30.GL_EXTENSIONS);
            if (ext == null || !ext.contains("GL_EXT_disjoint_timer_query")) { gpuState = -1; DiagLog.log("gpuTimer off: no GL_EXT_disjoint_timer_query"); return; }
            q = new int[RING];
            GLES30.glGenQueries(RING, q, 0);
            java.util.Arrays.fill(qBusy, false); qNext = 0;
            gpuState = 1;
            DiagLog.log("gpuTimer on renderer=" + GLES30.glGetString(GLES30.GL_RENDERER) + " version=" + GLES30.glGetString(GLES30.GL_VERSION));
        }
        poll();
        if (qBusy[qNext]) gSkipped++;   // GPU more than RING frames behind: this frame is not timed (never block)
        else { GLES30.glBeginQuery(TIME_ELAPSED, q[qNext]); qFid[qNext] = fid; qActive = true; }
        int err = GLES30.glGetError();
        if (err != GLES30.GL_NO_ERROR) {
            if (qActive) { GLES30.glEndQuery(TIME_ELAPSED); qActive = false; GLES30.glGetError(); }
            gpuState = -1;
            DiagLog.log("gpuTimer off: GL error 0x" + Integer.toHexString(err));
        }
    }

    /** GL thread, end of the callback (before eglSwapBuffers). */
    static void gpuEnd() {
        if (!qActive) return;
        GLES30.glEndQuery(TIME_ELAPSED);
        qBusy[qNext] = true; qNext = (qNext + 1) % RING; qActive = false;
    }

    private static void poll() {
        boolean any = false;
        for (int i = 0; i < RING; i++) {
            if (!qBusy[i]) continue;
            GLES30.glGetQueryObjectuiv(q[i], GLES30.GL_QUERY_RESULT_AVAILABLE, tmp, 0);
            if (tmp[0] == 0) continue;
            if (!any) { any = true; GLES30.glGetIntegerv(GPU_DISJOINT, tmp, 0); if (tmp[0] != 0) { gDisjoint++; disjointNow = true; } else disjointNow = false; }
            qBusy[i] = false;
            if (disjointNow) continue;   // clock changed while timing: result is meaningless
            GLES30.glGetQueryObjectuiv(q[i], GLES30.GL_QUERY_RESULT, tmp, 0);
            long ns = tmp[0] & 0xffffffffL;
            gN++; gSum += ns; gMax = Math.max(gMax, ns); if (ns > 8_000_000L) g8++; if (ns > 16_000_000L) g16++;
            gLast = ns; gLastFid = qFid[i];
            for (long s : slowFids) if (s == qFid[i] && s != 0) { DiagLog.log("slowGpu fid=" + s + " gpuUs=" + ns / 1000); break; }
        }
    }
    private static boolean disjointNow;

    /** GL thread: new EGL context (old query names are gone; probe again). */
    static void contextLost() { q = null; qActive = false; java.util.Arrays.fill(qBusy, false); if (gpuState > 0) gpuState = 0; }

    // ------------------------------------------------------------------ UI thread
    private static final String[] UI_NAMES = {"start", "lod", "window", "plan", "update", "coverage", "drawable", "publish"};
    static final int U_START = 0, U_LOD = 1, U_WINDOW = 2, U_PLAN = 3, U_UPDATE = 4, U_COVERAGE = 5, U_DRAWABLE = 6, U_PUBLISH = 7;
    private static final long[] ui = new long[8];
    private static long uiLapNs, uiStartNs, uiArmedUntil, uiLastVsync, uiPeriod, uiWin, uiVsyncs, uiJank, uiMaxGap, uiTouches,
            uiRefreshes, uiSlow, uiSlowLogged, uiSlowWin;
    private static boolean uiArmed, uiOn;
    private static final android.view.Choreographer.FrameCallback vsync = new android.view.Choreographer.FrameCallback() {
        @Override public void doFrame(long t) {
            if (uiLastVsync != 0) {
                long gap = t - uiLastVsync;
                uiVsyncs++; uiMaxGap = Math.max(uiMaxGap, gap);
                if (uiPeriod > 0 && gap > uiPeriod * 3 / 2) uiJank++;
            }
            uiLastVsync = t;
            long now = System.nanoTime();
            if (now - uiWin >= 1_000_000_000L) {
                DiagLog.log(String.format(java.util.Locale.US, "uiDiag vsyncs=%d jank=%d maxGapMs=%.1f periodMs=%.2f touches=%d refreshes=%d slowRefreshes=%d",
                        uiVsyncs, uiJank, uiMaxGap / 1e6, uiPeriod / 1e6, uiTouches, uiRefreshes, uiSlow));
                uiWin = now; uiVsyncs = uiJank = uiMaxGap = uiTouches = uiRefreshes = uiSlow = 0;
            }
            if (now < uiArmedUntil) android.view.Choreographer.getInstance().postFrameCallback(this);
            else { uiArmed = false; uiLastVsync = 0; }
        }
    };

    /** UI thread: touch event or camera refresh; keeps the vsync monitor running for 1.5 s after the last activity. */
    static void uiActive(float hz, boolean touch) {
        if (key("TESTAPP_FRAME_DIAG", 1d) < 0.5) return;
        long now = System.nanoTime();
        if (touch) uiTouches++;
        uiArmedUntil = now + 1_500_000_000L;
        if (hz > 1f) uiPeriod = (long) (1e9 / hz);
        if (!uiArmed) { uiArmed = true; uiLastVsync = 0; if (uiWin == 0) uiWin = now; android.view.Choreographer.getInstance().postFrameCallback(vsync); }
    }
    /** UI thread: start of one camera refresh (frameRefresh). */
    static void uiStart() {
        uiOn = key("TESTAPP_FRAME_DIAG", 1d) >= 0.5;
        if (!uiOn) return;
        java.util.Arrays.fill(ui, 0L);
        uiStartNs = uiLapNs = System.nanoTime();
    }
    static void uiLap(int slot) {
        if (!uiOn) return;
        long now = System.nanoTime();
        ui[slot] += now - uiLapNs; uiLapNs = now;
    }
    /** UI thread: end of one camera refresh; logs its split when slower than TESTAPP_SLOW_UI_MS (max 8 lines/s). */
    static void uiEnd(int tiles) {
        if (!uiOn) return;
        uiLap(U_PUBLISH);
        uiRefreshes++;
        long total = System.nanoTime() - uiStartNs;
        if (total < (long) (key("TESTAPP_SLOW_UI_MS", 8d) * 1e6)) return;
        uiSlow++;
        long now = System.nanoTime();
        if (now - uiSlowWin >= 1_000_000_000L) { uiSlowWin = now; uiSlowLogged = 0; }
        if (uiSlowLogged++ >= 8) return;
        StringBuilder b = new StringBuilder(200).append("slowUi totalUs=").append(total / 1000);
        for (int i = 0; i < UI_NAMES.length; i++) b.append(' ').append(UI_NAMES[i]).append("Us=").append(ui[i] / 1000);
        DiagLog.log(b.append(" tiles=").append(tiles).toString());
    }

    // ------------------------------------------------------------------ system sampler (own daemon thread)
    private static Thread sampler;
    static synchronized void startSampler(android.content.Context context) {
        if (sampler != null || !DiagLog.enabled()) return;
        final android.content.Context app = context.getApplicationContext();
        sampler = new Thread(() -> runSampler(app), "frame-diag");
        sampler.setDaemon(true);
        sampler.setPriority(Thread.MIN_PRIORITY);
        sampler.start();
    }

    private static void runSampler(android.content.Context app) {
        android.hardware.display.DisplayManager dm = app.getSystemService(android.hardware.display.DisplayManager.class);
        android.os.PowerManager power = app.getSystemService(android.os.PowerManager.class);
        android.view.Display display = dm == null ? null : dm.getDisplay(android.view.Display.DEFAULT_DISPLAY);
        if (display != null) {
            StringBuilder modes = new StringBuilder("displayModes current=").append(display.getMode().getRefreshRate()).append(" supported=");
            for (android.view.Display.Mode m : display.getSupportedModes())
                modes.append(m.getPhysicalWidth()).append('x').append(m.getPhysicalHeight()).append('@').append(m.getRefreshRate()).append(',');
            DiagLog.log(modes.toString());
        }
        int cpus = Runtime.getRuntime().availableProcessors();
        boolean freqOk = true;
        java.util.HashMap<Integer, Long> lastTicks = new java.util.HashMap<>();
        long lastGcCount = -1, lastGcTime = 0, lastBlkCount = 0, lastBlkTime = 0, lastFrames = -1, lastProc = -1;
        while (true) {
            long period = (long) key("TESTAPP_SYS_DIAG_MS", 1000d);
            try { Thread.sleep(period <= 0 ? 5000 : Math.max(250, period)); } catch (InterruptedException e) { return; }
            if (period <= 0 || key("TESTAPP_FRAME_DIAG", 1d) < 0.5) continue;
            try {
                long frames = glFrames;
                boolean idle = frames == lastFrames; lastFrames = frames;
                long gcCount = stat("art.gc.gc-count"), gcTime = stat("art.gc.gc-time");
                long blkCount = stat("art.gc.blocking-gc-count"), blkTime = stat("art.gc.blocking-gc-time");
                // per-thread CPU over the last period (/proc/self/task/<tid>/stat utime+stime, clock ticks of 10 ms)
                java.util.HashMap<Integer, Long> ticks = new java.util.HashMap<>();
                java.util.HashMap<Integer, String> names = new java.util.HashMap<>();
                long proc = 0;
                java.io.File[] tasks = new java.io.File("/proc/self/task").listFiles();
                if (tasks != null) for (java.io.File t : tasks) {
                    String s = read(new java.io.File(t, "stat"));
                    if (s == null) continue;
                    int open = s.indexOf('('), close = s.lastIndexOf(')');
                    if (open < 0 || close < 0) continue;
                    String[] f = s.substring(close + 2).split(" ");
                    if (f.length < 13) continue;
                    long tk = Long.parseLong(f[11]) + Long.parseLong(f[12]);   // fields 14/15 (utime, stime)
                    int tid = Integer.parseInt(t.getName());
                    ticks.put(tid, tk); names.put(tid, s.substring(open + 1, close)); proc += tk;
                }
                java.util.ArrayList<long[]> deltas = new java.util.ArrayList<>();
                for (java.util.Map.Entry<Integer, Long> e : ticks.entrySet()) {
                    Long before = lastTicks.get(e.getKey());
                    long d = before == null ? 0 : e.getValue() - before;
                    if (d > 0) deltas.add(new long[] {d, e.getKey()});
                }
                lastTicks = ticks;
                long procDelta = lastProc < 0 ? 0 : proc - lastProc; lastProc = proc;
                if (idle || lastGcCount < 0) { lastGcCount = gcCount; lastGcTime = gcTime; lastBlkCount = blkCount; lastBlkTime = blkTime; continue; }
                deltas.sort((a, b) -> Long.compare(b[0], a[0]));
                StringBuilder top = new StringBuilder();
                for (int i = 0; i < Math.min(6, deltas.size()); i++)
                    top.append(i == 0 ? "" : ",").append(names.get((int) deltas.get(i)[1]).replace(' ', '_')).append(':').append(deltas.get(i)[0] * 10);
                StringBuilder freq = new StringBuilder();
                if (freqOk) for (int c = 0; c < cpus; c++) {
                    String v = read(new java.io.File("/sys/devices/system/cpu/cpu" + c + "/cpufreq/scaling_cur_freq"));
                    if (v == null) { if (c == 0) { freqOk = false; DiagLog.log("sysDiag cpufreq unreadable"); } freq.append(c == 0 ? "" : ",").append('?'); continue; }
                    freq.append(c == 0 ? "" : ",").append(Long.parseLong(v.trim()) / 1000);
                }
                Runtime rt = Runtime.getRuntime();
                int thermal = power != null && android.os.Build.VERSION.SDK_INT >= 29 ? power.getCurrentThermalStatus() : -1;
                float hz = display == null ? 0f : display.getRefreshRate();
                DiagLog.log("sysDiag gc=" + (gcCount - lastGcCount) + " gcMs=" + (gcTime - lastGcTime) + " blockingGc=" + (blkCount - lastBlkCount)
                        + " blockingGcMs=" + (blkTime - lastBlkTime) + " heapMB=" + ((rt.totalMemory() - rt.freeMemory()) >> 20)
                        + " nativeMB=" + (android.os.Debug.getNativeHeapAllocatedSize() >> 20) + " thermal=" + thermal + " hz=" + hz
                        + " procCpuMs=" + procDelta * 10 + " cpuMHz=" + freq + " topThreadsMs=" + top);
                lastGcCount = gcCount; lastGcTime = gcTime; lastBlkCount = blkCount; lastBlkTime = blkTime;
            } catch (RuntimeException e) { DiagLog.log("sysDiag error " + e); }
        }
    }
    private static long stat(String name) {
        try { String v = android.os.Debug.getRuntimeStat(name); return v == null ? -1 : Long.parseLong(v); }
        catch (RuntimeException e) { return -1; }
    }
    private static String read(java.io.File f) {
        try (java.io.FileInputStream in = new java.io.FileInputStream(f)) {
            byte[] buf = new byte[512]; int n = in.read(buf);
            return n <= 0 ? null : new String(buf, 0, n, java.nio.charset.StandardCharsets.US_ASCII);
        } catch (java.io.IOException | SecurityException e) { return null; }
    }
}
