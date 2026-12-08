package com.iosmaps.renderer.demo;

/** Purpose: host checks for the whole-app J/N/G admission rule (MemoryGovernor).
 * Invocation: javac -d /tmp/mg MemoryGovernor.java MemoryGovernorHostTest.java && java -cp /tmp/mg
 * com.iosmaps.renderer.demo.MemoryGovernorHostTest. Contract: fake heap/clock, no Android; checks policy only,
 * not phone memory behaviour. */
public final class MemoryGovernorHostTest {
    private static final long M = MemoryGovernor.MIB;
    private static long used = 100 * M, now = 1000;
    private static void check(boolean ok, String what) { if (!ok) throw new AssertionError(what); System.out.println("PASS " + what); }
    private static MemoryGovernor gov() {
        used = 100 * M; now = 1000;
        MemoryGovernor g = new MemoryGovernor(new MemoryGovernor.Heap() {
            @Override public long used() { return used; }
            @Override public long max() { return 512 * M; }
        }, () -> now);
        g.configure(true, 256 * M, 192 * M, 256 * M, 64 * M, 64 * M, 48 * M);
        return g;
    }
    public static void main(String[] args) {
        MemoryGovernor g = gov();
        g.report("tiles", MemoryGovernor.J, 180 * M);
        check(g.tryReserve("tiles", 20 * M, 0, 0, false) == null, "ordinary job cannot use the workspace (180+20 > 192)");
        MemoryGovernor.Grant a = g.tryReserve("tiles", 20 * M, 0, 0, true);
        check(a != null && a.usedWorkspace, "replacement job may use the workspace");
        check(g.tryReserve("tiles", 60 * M, 0, 0, true) == null, "replacement still bounded by the cap (180+20+60 > 256)");
        a.release(); a.release();
        check(g.reserved(MemoryGovernor.J) == 0 && g.openGrants() == 0, "release is idempotent and frees the reservation");

        g = gov();
        MemoryGovernor.Grant b = g.tryReserve("tiles", 100 * M, 0, 0, false);
        MemoryGovernor.Grant c = g.tryReserve("tiles", 100 * M, 0, 0, false);
        check(b != null && c == null, "parallel reservations count against each other before any bytes exist");
        b.release();

        g = gov();
        used = 380 * M;   // guard = 512 - 128 = 384
        check(g.tryReserve("tiles", 10 * M, 0, 0, true) == null, "measured heap guard refuses even replacement work");
        used = 300 * M;
        check(g.tryReserve("tiles", 10 * M, 0, 0, true) != null, "guard recovers when measured heap drops");

        g = gov();
        g.report("gpuTiles", MemoryGovernor.G, 200 * M);
        check(!g.fits(MemoryGovernor.G, 10 * M, false), "ordinary GPU upload refused past cap - workspace (208)");
        check(g.fits(MemoryGovernor.G, 10 * M, true), "on-screen GPU upload may use the workspace");
        check(g.headroom(MemoryGovernor.G, false) == 8 * M, "headroom for ordinary owners");

        g = gov();
        g.trim();
        check(g.tryReserve("tiles", M, 0, 0, false) == null, "after trim, ordinary grants wait");
        check(g.tryReserve("tiles", M, 0, 0, true) != null, "after trim, replacement work continues");
        now += MemoryGovernor.TRIM_HOLD_MS + 1;
        check(g.tryReserve("tiles", M, 0, 0, false) != null, "trim hold expires");

        g = gov();
        g.tryReserve("sat", M, M, 0, false); g.tryReserve("tiles", M, 0, 0, false);
        g.forget("sat");
        check(g.openGrants() == 1 && g.reserved(MemoryGovernor.N) == 0, "forget(owner) releases only that owner's grants");

        g = gov();
        g.configure(false, 1, 1, 1, 0, 0, 0);
        check(g.tryReserve("tiles", 500 * M, 0, 0, false) != null && g.fits(MemoryGovernor.G, 500 * M, false),
                "disabled governor grants everything (old behaviour)");
        g.report("x", MemoryGovernor.J, Long.MAX_VALUE); g.report("y", MemoryGovernor.J, Long.MAX_VALUE);
        g.configure(true, 256 * M, 192 * M, 256 * M, 64 * M, 64 * M, 48 * M);
        check(g.tryReserve("tiles", M, 0, 0, true) == null, "saturating sums never wrap into spare capacity");
        System.out.println(g.diag(0));
    }
}
