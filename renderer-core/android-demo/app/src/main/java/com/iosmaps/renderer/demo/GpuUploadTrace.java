package com.iosmaps.renderer.demo;

import java.util.ArrayList;
import java.util.List;

/** Purpose: retain every callback's numeric upload evidence without formatting on GL.
 * Invocation: DiagLog.frame on GL; drain on the existing diagnostics upload worker.
 * Contract: fixed 1024-record ring, drop oldest with cumulative loss/high-water counts.
 * Snapshot copy holds the monitor briefly; string encoding happens after releasing it.
 * v1 rows: frame,context,revision,requested,mode,startUs,intervalUs,wallUs,bytes,foregroundUs,treeSetupUs,outcome.
 * v2 appends five actual-backend byte counts and five adopted-job foreground times.
 * Synchronous bytes are written/submitted/adopted together; fallback path time is
 * charged to its adopted backend, not presented as isolated backend API time.
 * foregroundUs includes JNI copy/preparation/API time, not GPU completion; pack/copy/API
 * are not separately measured. No display-present timing or texture costs are implied.
 * Tree setup includes the existing JNI atlas-source copy, so its mixed cost stays separate.
 * Verification: host JVM exercises sequence coverage, overflow, length and throughput.
 */
final class GpuUploadTrace {
    private static final int CAPACITY = 1024, FIELDS = 23, LINE_LIMIT = 560;
    private final long[] ring = new long[CAPACITY * FIELDS];
    private int first, count, high;
    private long dropped;

    void record(long session, long frame, long context, long revision, int requested, int mode,
                            long startUs, long intervalUs, long wallUs, long bytes, long foregroundUs, long treeSetupUs, int outcome) {
        record(session, frame, context, revision, requested, mode, startUs, intervalUs, wallUs,
                bytes, foregroundUs, treeSetupUs, outcome, null, null);
    }

    // Purpose: copy bounded method counters into the same callback record atomically.
    // Invocation: DiagLog.frame; arrays are render-owner scratch, copied before return.
    // Contract: exactly five enum slots; no retained mutable arrays or GL-thread text.
    // Verification: mixed-method tuple, ring overflow, concurrency and throughput tests.
    synchronized void record(long session, long frame, long context, long revision, int requested, int mode,
                            long startUs, long intervalUs, long wallUs, long bytes, long foregroundUs, long treeSetupUs,
                            int outcome, long[] methodBytes, long[] methodNanos) {
        if (count == CAPACITY) { first = (first + 1) % CAPACITY; count--; dropped++; }
        int at = ((first + count) % CAPACITY) * FIELDS;
        ring[at++] = session; ring[at++] = frame; ring[at++] = context; ring[at++] = revision;
        ring[at++] = requested; ring[at++] = mode; ring[at++] = startUs; ring[at++] = intervalUs;
        ring[at++] = wallUs; ring[at++] = bytes; ring[at++] = foregroundUs; ring[at++] = treeSetupUs; ring[at++] = outcome;
        for (int method = 0; method < 5; method++) ring[at++] = methodBytes == null ? (method == 0 ? bytes : 0) : methodBytes[method];
        for (int method = 0; method < 5; method++) ring[at++] = methodNanos == null
                ? (method == 0 ? foregroundUs + treeSetupUs : 0) : methodNanos[method] / 1000;
        count++; high = Math.max(high, count);
    }

    List<String> drain(long queueDropped) {
        long[] snapshot;
        long lost;
        int peak;
        synchronized (this) {
            snapshot = new long[count * FIELDS];
            for (int i = 0; i < count; i++) System.arraycopy(ring, ((first + i) % CAPACITY) * FIELDS,
                    snapshot, i * FIELDS, FIELDS);
            first = count = 0; lost = dropped; peak = high;
        }
        List<String> result = new ArrayList<>();
        if (snapshot.length == 0) return result;
        result.add("guLoss v=1 frameDropped=" + lost + " queueDropped=" + queueDropped + " high=" + peak);
        StringBuilder line = new StringBuilder();
        long session = -1;
        int tuples = 0;
        for (int at = 0; at < snapshot.length; at += FIELDS) {
            StringBuilder tuple = new StringBuilder();
            for (int i = 1; i < FIELDS; i++) {
                if (i > 1) tuple.append(',');
                tuple.append(snapshot[at + i]);
            }
            if (session != snapshot[at] || tuples == 16 || line.length() + tuple.length() + 1 > LINE_LIMIT) {
                if (line.length() != 0) result.add(line.toString());
                session = snapshot[at];
                line = new StringBuilder("guFrame v=2 s=" + session + " rows=");
                tuples = 0;
            } else line.append(';');
            line.append(tuple);
            tuples++;
        }
        if (line.length() != 0) result.add(line.toString());
        return result;
    }
}
