package com.iosmaps.renderer.demo;

import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;
import java.util.function.LongSupplier;

/** Purpose: ONE memory budget for the whole app across Java heap (J), native (N) and GPU (G) memory
 * (Claude 2026-12-08, user: "one memory budget for the whole app ... every job reserves its memory before it starts,
 * and anything that doesn't fit waits while the current map stays on screen"). Plan: /tmp/codex-oom/plan.md section 3
 * (Codex Sol 6.1, plan-only), journal projects/iosmaps-rea/claude-review/renderer-oom-20261207/JOURNAL.md.
 *
 * Invocation: owners REPORT what they hold now (TileStore decoded tiles, NativeGpuRenderer tile buffers and their
 * retained native copies, SatelliteTiles textures and ready pool, LiveFlyover meshes, MapRoadLabels atlas pages).
 * Work that will allocate RESERVES its estimated peak first: tryReserve() for asynchronous jobs (a Grant that is
 * released when the job's result is published or dropped), fits() for synchronous GL uploads that add their bytes
 * to their owner's report straight after.
 *
 * Contract: in every domain, sum(reported live) + sum(open grants) + request <= limit. Ordinary work (prefetch,
 * edge ring, idle 3D warm-up, satellite, labels) may use cap - workspace; REPLACEMENT work (a tile the screen is
 * waiting for) may also use the workspace, so a full cache can never starve what is on screen. For J there is also
 * the measured guard: measured heap used + open J grants + request <= heapMax - max(64 MiB, heapMax / 4).
 * A refusal never allocates; the caller keeps showing what it has and retries only when something changes.
 * After an Android trim signal ordinary grants are refused for TRIM_HOLD_MS.
 * Future detail mode reserves its road/label/fade overlap through the same tryReserve (plan section 3, overlap
 * allowance about 32 J / 32 N / 48 G MiB) - it gets no separate budget.
 *
 * Caps are starting values (live keys TESTAPP_MEM_J_MB / N_MB / G_MB and *_WS_MB), not measured OS limits; the
 * memGov diagnostics line (once a second) shows what each owner really holds. Pure Java (no Android imports) so
 * MemoryGovernorHostTest runs on the box. Thread-safe: every method synchronizes on this object, owners only push
 * numbers, nothing blocks or calls back into owners while holding the lock.
 * Verification: MemoryGovernorHostTest (host); phone behaviour unverified until the diagnostics build is used. */
final class MemoryGovernor {
    static final int J = 0, N = 1, G = 2;
    private static final String[] NAMES = {"J", "N", "G"};
    static final long MIB = 1L << 20;
    static final long TRIM_HOLD_MS = 2000;

    /** Measured Java heap; replaced in host tests. */
    interface Heap { long used(); long max(); }
    interface Clock { long millis(); }

    static final MemoryGovernor INSTANCE = new MemoryGovernor(new Heap() {
        @Override public long used() { Runtime r = Runtime.getRuntime(); return r.totalMemory() - r.freeMemory(); }
        @Override public long max() { return Runtime.getRuntime().maxMemory(); }
    }, System::currentTimeMillis);

    private final Heap heap;
    private final Clock clock;
    private boolean enabled = true;
    private final long[] cap = new long[3], workspace = new long[3];
    private final long[] reserved = new long[3], peak = new long[3];
    private final Map<String, long[]> live = new HashMap<>();
    private final Set<Grant> open = new HashSet<>();
    private final long[] refusedBy = new long[4];   // J, N, G, measured heap guard
    private long grants, workspaceGrants, trimUntil, lastGcHint;
    private LongSupplier gcHint;

    MemoryGovernor(Heap heap, Clock clock) {
        this.heap = heap; this.clock = clock;
        long h = heap.max();
        configure(true, Math.min(256 * MIB, h / 2), 256 * MIB, 448 * MIB, 64 * MIB, 64 * MIB, 48 * MIB);
    }

    /** Live tuning (TileStore pushes FlyoverRules values once per pump). Disabled = everything is granted, only measured. */
    synchronized void configure(boolean on, long capJ, long capN, long capG, long wsJ, long wsN, long wsG) {
        enabled = on;
        cap[J] = capJ; cap[N] = capN; cap[G] = capG;
        workspace[J] = Math.min(wsJ, capJ); workspace[N] = Math.min(wsN, capN); workspace[G] = Math.min(wsG, capG);
    }
    /** Background GC request used when the measured heap guard alone refuses and nothing else can free memory. */
    synchronized void setGcHint(LongSupplier hint) { gcHint = hint; }

    /** An owner's current holdings (replaces its previous report). Negative values are clamped to 0. */
    synchronized void report(String owner, int domain, long bytes) {
        long[] v = live.get(owner);
        if (v == null) { v = new long[3]; live.put(owner, v); }
        v[domain] = Math.max(0, bytes);
        for (int d = 0; d < 3; d++) peak[d] = Math.max(peak[d], liveSum(d) + reserved[d]);
    }
    synchronized void forget(String owner) {
        live.remove(owner);
        java.util.Iterator<Grant> it = open.iterator();
        while (it.hasNext()) { Grant g = it.next(); if (g.owner.equals(owner)) { g.closed = true; unreserve(g); it.remove(); } }
    }

    /** Reserved bytes for one job. release() is idempotent; every completion/cancel path must call it. */
    final class Grant {
        final String owner; final long j, n, g; final boolean usedWorkspace;
        private boolean closed;
        Grant(String owner, long j, long n, long g, boolean usedWorkspace) {
            this.owner = owner; this.j = j; this.n = n; this.g = g; this.usedWorkspace = usedWorkspace;
        }
        void release() {
            synchronized (MemoryGovernor.this) {
                if (closed) return;
                closed = true; open.remove(this); unreserve(this);
            }
        }
    }

    /** Reserve a job's peak before it allocates. Null = does not fit now (nothing reserved, nothing allocated). */
    synchronized Grant tryReserve(String owner, long j, long n, long g, boolean replacement) {
        j = Math.max(0, j); n = Math.max(0, n); g = Math.max(0, g);
        if (!enabled) return grant(owner, j, n, g, false);
        int blocked = blocker(new long[] {j, n, g}, replacement);
        if (blocked >= 0) { refusedBy[blocked]++; maybeHintGc(blocked); return null; }
        boolean ws = !fitsDomains(new long[] {j, n, g}, false);
        if (ws) workspaceGrants++;
        return grant(owner, j, n, g, ws);
    }
    /** Synchronous check for GL-thread uploads; the caller adds the bytes to its own report right after. */
    synchronized boolean fits(int domain, long bytes, boolean replacement) {
        if (!enabled) return true;
        long[] req = new long[3]; req[domain] = Math.max(0, bytes);
        int blocked = blocker(req, replacement);
        if (blocked >= 0) { refusedBy[blocked]++; return false; }
        return true;
    }
    /** Bytes an ordinary owner may still add in one domain (for owners with their own eviction loop, e.g. Satellite). */
    synchronized long headroom(int domain, boolean replacement) {
        if (!enabled) return Long.MAX_VALUE / 4;
        long limit = cap[domain] - (replacement ? 0 : workspace[domain]);
        return Math.max(0, limit - liveSum(domain) - reserved[domain]);
    }
    synchronized long live(String owner, int domain) { long[] v = live.get(owner); return v == null ? 0 : v[domain]; }
    /** Android onTrimMemory: refuse ordinary (prefetch/warm-up) grants for TRIM_HOLD_MS; replacement work continues. */
    synchronized void trim() { trimUntil = clock.millis() + TRIM_HOLD_MS; }
    synchronized int openGrants() { return open.size(); }
    synchronized long reserved(int domain) { return reserved[domain]; }

    /** One-line diagnostics (logged once a second by TileStore). Native measured value is passed in (Android API). */
    synchronized String diag(long nativeMeasured) {
        StringBuilder b = new StringBuilder("memGov v=1 on=").append(enabled);
        for (int d = 0; d < 3; d++) {
            b.append(' ').append(NAMES[d]).append("=").append(liveSum(d) / MIB).append('+').append(reserved[d] / MIB)
                    .append('/').append(cap[d] / MIB).append(" ws").append(NAMES[d]).append('=').append(workspace[d] / MIB)
                    .append(" peak").append(NAMES[d]).append('=').append(peak[d] / MIB);
        }
        long h = heap.max();
        b.append(" heapUsedMB=").append(heap.used() / MIB).append(" heapGuardMB=").append(heapGuard(h) / MIB)
                .append(" nativeHeapMB=").append(nativeMeasured / MIB)
                .append(" grants=").append(grants).append(" open=").append(open.size())
                .append(" wsGrants=").append(workspaceGrants)
                .append(" refused=").append(refusedBy[J]).append('/').append(refusedBy[N]).append('/').append(refusedBy[G])
                .append('/').append(refusedBy[3]).append(" trimHold=").append(clock.millis() < trimUntil)
                .append(" owners=");
        boolean first = true;
        for (Map.Entry<String, long[]> e : live.entrySet()) {
            if (!first) b.append(','); first = false;
            long[] v = e.getValue();
            b.append(e.getKey()).append(':').append(v[J] / MIB).append('/').append(v[N] / MIB).append('/').append(v[G] / MIB);
        }
        return b.toString();
    }

    // ---- internals (caller holds the lock) ----
    private Grant grant(String owner, long j, long n, long g, boolean ws) {
        Grant out = new Grant(owner, j, n, g, ws);
        open.add(out); grants++;
        reserved[J] += j; reserved[N] += n; reserved[G] += g;
        for (int d = 0; d < 3; d++) peak[d] = Math.max(peak[d], liveSum(d) + reserved[d]);
        return out;
    }
    private void unreserve(Grant g) {
        reserved[J] = Math.max(0, reserved[J] - g.j);
        reserved[N] = Math.max(0, reserved[N] - g.n);
        reserved[G] = Math.max(0, reserved[G] - g.g);
    }
    private long liveSum(int d) { long s = 0; for (long[] v : live.values()) s = sat(s, v[d]); return s; }
    private static long sat(long a, long b) { return b > Long.MAX_VALUE - a ? Long.MAX_VALUE : a + b; }
    private static long heapGuard(long max) { return max - Math.max(64 * MIB, max / 4); }
    private boolean fitsDomains(long[] req, boolean replacement) {
        for (int d = 0; d < 3; d++) {
            if (req[d] == 0) continue;
            long limit = cap[d] - (replacement ? 0 : workspace[d]);
            if (sat(sat(liveSum(d), reserved[d]), req[d]) > limit) return false;
        }
        return true;
    }
    /** -1 = fits; else the first blocking domain (0-2) or 3 = measured heap guard. */
    private int blocker(long[] req, boolean replacement) {
        if (!replacement && clock.millis() < trimUntil) return J;
        for (int d = 0; d < 3; d++) {
            if (req[d] == 0) continue;
            long limit = cap[d] - (replacement ? 0 : workspace[d]);
            if (sat(sat(liveSum(d), reserved[d]), req[d]) > limit) return d;
        }
        if (req[J] > 0 && sat(sat(heap.used(), reserved[J]), req[J]) > heapGuard(heap.max())) return 3;
        return -1;
    }
    /** Heap guard refusals can be uncollected garbage: ask for one background GC at most every 2 s. */
    private void maybeHintGc(int blocked) {
        if (blocked != 3 || gcHint == null) return;
        long now = clock.millis();
        if (now - lastGcHint < 2000) return;
        lastGcHint = now;
        gcHint.getAsLong();
    }
}
