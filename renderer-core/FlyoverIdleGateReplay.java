package com.iosmaps.renderer.demo;

import java.nio.file.Files;
import java.nio.file.Path;

/** Purpose: replay recorded phone camera ages and visible readiness through the real idle gate.
 * Invocation: host JVM with TSV exported from phone-trace-0658.json; no Android runtime or mocks.
 * Contract: tests the policy only, not GPU behavior or a new phone performance claim.
 * Verification: every input row is reconciled; both admitted and rejected cases are required.
 */
public final class FlyoverIdleGateReplay {
    public static void main(String[] args) throws Exception {
        int admitted = 0, rejected = 0, rows = 0;
        for (String line : Files.readAllLines(Path.of(args[0]))) {
            String[] f = line.split("\t");
            long now = Long.parseLong(f[0]), age = Long.parseLong(f[1]);
            long frameAge = Long.parseLong(f[2]), duration = Long.parseLong(f[3]);
            boolean busy = Boolean.parseBoolean(f[4]);
            FlyoverIdleGate gate = new FlyoverIdleGate();
            gate.configure(true, 1000, 1500, 4_000_000);
            gate.update(now - age, false, true, false);
            gate.activity(now - age);
            gate.update(now, false, true, busy);
            gate.frame(now - frameAge, duration, busy);
            boolean actual = gate.allows(now);
            boolean expected = Boolean.parseBoolean(f[5]);
            if (actual != expected) throw new AssertionError("record " + rows + ": " + line);
            if (actual) admitted++; else rejected++;
            // These are policy transitions applied to the same recorded inputs, not invented tiles.
            gate.update(now, true, true, false);
            if (!gate.isEnabled() || gate.isWarming() || gate.allows(now)) throw new AssertionError("promotion");
            gate.update(now, false, false, false);
            if (gate.allows(now)) throw new AssertionError("paused lifecycle");
            gate.configure(false, 1000, 1500, 4_000_000);
            if (gate.allows(now)) throw new AssertionError("disabled trial");
            rows++;
        }
        if (rows != 9 || admitted == 0 || rejected == 0) throw new AssertionError("coverage " + rows);
        System.out.println("IDLE_GATE_REAL_TRACE_PASS rows=" + rows + " admitted=" + admitted + " rejected=" + rejected);
    }
}
