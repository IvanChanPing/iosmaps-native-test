package com.iosmaps.renderer.demo;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;

/** Purpose: exercise production selection and numeric encoding without Android/GL.
 * Invocation: host javac with GpuUploadMethod/GpuUploadTrace; java ...verify_gpu_upload OUT.
 * Contract: emitted data is labelled host numeric evidence, never a phone capture.
 * Verification: five candidate permutations, bounded overflow, session changes, line
 * lengths, concurrency coverage and a 120-callback/s throughput envelope.
 */
public final class verify_gpu_upload {
    private static void require(boolean value, String message) {
        if (!value) throw new AssertionError(message);
    }
    public static void main(String[] args) throws Exception {
        verifyJobs();
        for (int method = 0; method < 5; method++) {
            int[] candidates = GpuUploadMethod.candidates(method);
            boolean[] seen = new boolean[5];
            require(candidates[0] == method, "Preference must be first");
            for (int candidate : candidates) {
                require(!seen[candidate], "Candidate repeated"); seen[candidate] = true;
            }
            if (method != 0) require(candidates[4] == 0, "Current safety path must be last");
        }
        for (int invalid : new int[]{-1, 5, Integer.MAX_VALUE}) {
            boolean rejected = false;
            try { GpuUploadMethod.candidates(invalid); } catch (IllegalArgumentException expected) { rejected = true; }
            require(rejected, "Invalid method accepted");
        }
        GpuUploadTrace trace = new GpuUploadTrace();
        long start = System.nanoTime();
        for (int i = 1; i <= 360; i++) trace.record(123, i, 1, i / 72, i / 72 % 5, i % 4,
                i * 8333L, 8333, 1000 + i, i % 2 == 0 ? 1048576 : 0, 100, 25, i % 3);
        long recordNanos = System.nanoTime() - start;
        List<String> lines = trace.drain(0);
        int tuples = 0, bytes = 0;
        for (String line : lines) {
            require(line.length() <= 560, "Line exceeds timestamp-safe cap");
            if (line.startsWith("guFrame")) require(line.substring(line.indexOf("rows=") + 5).split(";").length <= 16,
                    "Tuple batch exceeds reducer contract");
            bytes += ("123456.123 " + line + "\n").getBytes(StandardCharsets.UTF_8).length;
            if (line.startsWith("guFrame")) tuples += line.substring(line.indexOf("rows=") + 5).split(";").length;
        }
        require(tuples == 360, "Callbacks sampled/lost");
        GpuUploadTrace mixed = new GpuUploadTrace();
        long[] methodBytes = {20, 40, 0, 0, 0}, methodNanos = {1000, 2000, 0, 0, 0};
        mixed.record(7, 1, 1, 1, 1, 0, 1, 1, 4, 60, 3, 0, 0, methodBytes, methodNanos);
        methodBytes[1] = 999; methodNanos[1] = 999000;
        require(mixed.drain(0).get(1).endsWith(",20,40,0,0,0,1,2,0,0,0"), "Backend scratch arrays were not copied");
        require(bytes < 48 * 1024, "120 Hz frames leave insufficient uploader headroom");
        require(trace.drain(0).isEmpty(), "Drain repeated callbacks");
        Files.write(Path.of(args[0]), lines, StandardCharsets.UTF_8);
        for (int i = 1; i <= 1100; i++) trace.record(124, i, 2, 0, 0, -1, i, 0, 0, 0, 0, 0, 0);
        List<String> overflow = trace.drain(7);
        require(overflow.get(0).contains("frameDropped=76 queueDropped=7 high=1024"), "Loss is not explicit");
        require(overflow.get(1).contains("rows=77,"), "Ring must drop oldest");
        GpuUploadTrace compact = new GpuUploadTrace();
        for (int i = 1; i <= 100; i++) compact.record(1, i, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        for (String line : compact.drain(0)) if (line.startsWith("guFrame"))
            require(line.substring(line.indexOf("rows=") + 5).split(";").length <= 16, "Tiny tuples exceed parser cap");
        GpuUploadTrace concurrent = new GpuUploadTrace();
        Thread writer = new Thread(() -> {
            for (int i = 1; i <= 500; i++) concurrent.record(125, i, 1, 0, 0, 0, i, 1, 1, 1, 1, 0, 0);
        });
        writer.start();
        List<String> concurrentLines = new ArrayList<>();
        concurrentLines.addAll(concurrent.drain(0)); writer.join(); concurrentLines.addAll(concurrent.drain(0));
        long total = concurrentLines.stream().filter(s -> s.startsWith("guFrame"))
                .mapToInt(s -> s.substring(s.indexOf("rows=") + 5).split(";").length).sum();
        require(total == 500, "Concurrent drain lost callbacks");
        System.out.println("PASS methods=5 mixedSnapshot=1 frames=" + tuples + " bytesPer3s=" + bytes
                + " recordNanos=" + recordNanos + " overflowDropped=76 concurrentFrames=" + total);
    }

    /** Purpose: check the production ready/adopt contract before introducing workers.
     * Invocation: same host verifier as enum/telemetry checks; no Android substitute.
     * Contract: test handles exercise ownership only, never count as phone/GPU proof.
     * Verification: dedup, pending, revision capture, content replacement, loss and error.
     */
    private static void verifyJobs() {
        List<Long> released = new ArrayList<>();
        List<String> events = new ArrayList<>();
        GpuUploadJobs jobs = new GpuUploadJobs(events::add, released::add);
        jobs.contextLost(1);
        Object token = new Object();
        for (int kind = 0; kind < 6; kind++) {
            final long id = kind + 1;
            GpuUploadJobs.Key key = new GpuUploadJobs.Key(7, kind, 3, token);
            long got = jobs.upload(key, 1, 0, 20, () -> allocation(id));
            require(got == id && jobs.adopted(id), "Ready job was not adopted");
            require(jobs.upload(key, 2, 4, 20, () -> { throw new AssertionError("Resident resubmission"); }) == id,
                    "Preference switch invalidated resident");
        }
        require(jobs.liveBytes() == 120 && jobs.pending() == 0, "Per-family bytes mismatch");
        GpuUploadJobs.Key pendingKey = new GpuUploadJobs.Key(8, 3, 0, token);
        GpuUploadJobs.Job pending = jobs.reserve(pendingKey, 5, 2, 20);
        require(jobs.reserve(pendingKey, 6, 3, 20) == pending && jobs.pending() == 1,
                "Pending work duplicated on switch");
        require(jobs.adopt(pending) == 0, "Published before ready");
        pending.state = GpuUploadJobs.State.SUBMITTED;
        require(jobs.ready(pending, allocation(10)) && jobs.adopt(pending) == 10,
                "Captured preference job rejected");
        require(pending.revision == 5 && pending.requested == 2, "Captured preference changed");
        jobs.retire(10);
        require(released.equals(List.of(10L)) && !jobs.adopted(10), "Retirement ownership mismatch");
        GpuUploadJobs.Key changed = new GpuUploadJobs.Key(7, 0, 3, new Object());
        require(jobs.upload(changed, 7, 1, 20, () -> allocation(11)) == 11, "New content reused old ID");
        GpuUploadJobs.Job obsolete = jobs.reserve(new GpuUploadJobs.Key(9, 0, 0, token), 8, 3, 20);
        obsolete.state = GpuUploadJobs.State.SUBMITTED;
        jobs.contextLost(2);
        require(!jobs.ready(obsolete, allocation(12)) && released.equals(List.of(10L)),
                "Old-context completion deleted a new-context name");
        require(jobs.liveBytes() == 0 && jobs.pending() == 0, "Context loss retained allocations");
        GpuUploadJobs.Key errorKey = new GpuUploadJobs.Key(9, 0, 0, token);
        boolean failed = false;
        try { jobs.upload(errorKey, 9, 0, 20, () -> { throw new IllegalStateException("injected upload error"); }); }
        catch (IllegalStateException expected) { failed = true; }
        require(failed && jobs.pending() == 0 && jobs.liveBytes() == 0, "Failed upload published bytes");
        require(jobs.upload(errorKey, 9, 0, 20, () -> allocation(13)) == 13, "Failure poisoned resource identity");
        boolean malformed = false;
        try { new GpuUploadJobs.Allocation(new long[]{1,0,0,0,21,0,0,0,1,0}, 20); }
        catch (IllegalArgumentException expected) { malformed = true; }
        require(malformed, "Wrong descriptor length was adopted");
        GpuUploadJobs.Key mismatchKey = new GpuUploadJobs.Key(10, 0, 0, token);
        require(jobs.upload(mismatchKey, 10, 0, 21, () -> allocation(14)) == 14
                && jobs.bytes(14) == 20 && jobs.liveBytes() == 40, "Native lengths did not own adoption/accounting");
        require(events.stream().anyMatch(line -> line.contains("expected=21 actual=20 action=adopt-native")),
                "Byte mismatch was silent");
        GpuUploadJobs.Key replacedKey = new GpuUploadJobs.Key(11, 0, 0, token);
        GpuUploadJobs.Job replaced = jobs.reserve(replacedKey, 11, 0, 20);
        require(jobs.upload(replacedKey, 11, 0, 20, () -> {
            replaced.state = GpuUploadJobs.State.SUBMITTED;
            require(jobs.ready(replaced, allocation(15)), "Replacement setup failed");
            jobs.adopt(replaced); jobs.retire(15);
            return allocation(16);
        }) == 0 && released.contains(16L) && jobs.pending() == 0, "Rejected native allocation leaked");
        require(jobs.upload(replacedKey, 12, 0, 20, () -> allocation(17)) == 17, "Rejected job did not re-reserve");
        GpuUploadJobs.Key lostKey = new GpuUploadJobs.Key(12, 0, 0, token);
        require(jobs.upload(lostKey, 13, 0, 20, () -> {
            jobs.contextLost(3); return allocation(18);
        }) == 0 && !released.contains(18L) && jobs.pending() == 0, "Lost-context result deleted a new name");
        require(jobs.upload(lostKey, 14, 0, 20, () -> allocation(19)) == 19, "Lost job did not re-reserve");
        require(events.stream().allMatch(line -> line.length() < 560), "Lifecycle log exceeds uploader cap");
        // Purpose: exercise actual frame-spanning submission without fabricated GL.
        // Invocation: production uploadAsync owner. Contract: one native submission,
        // pending survives selection changes; only a ready descriptor is adopted.
        // Verification: dedup, native method identity, explicit cancel and loss.
        GpuUploadJobs.Key async = new GpuUploadJobs.Key(21, 0, 0, token);
        int[] submits = {0};
        require(jobs.uploadAsync(async, 20, 2, 20, () -> { submits[0]++; return 31; }, id -> null) == 0,
                "Pending async allocation was adopted");
        int beforePendingEvents = events.size();
        for (int attempt = 0; attempt < 120; ++attempt)
            require(jobs.uploadAsync(async, 21, 0, 20, () -> { throw new AssertionError("Capacity resubmission"); },
                    id -> null) == 0, "Capacity pending allocation was adopted before recovery");
        require(events.size() == beforePendingEvents && jobs.pending() == 1,
                "Capacity pending emitted failed attempts or duplicated jobs");
        require(jobs.uploadAsync(async, 21, 0, 20, () -> { throw new AssertionError("Async resubmission"); },
                id -> new GpuUploadJobs.Allocation(new long[]{id,2,9,16,20,0,0,0,1,0},20)) == 31
                && submits[0] == 1 && jobs.backend(31) == 2, "Async capture/dedup/ready failed");
        GpuUploadJobs.Key cancel = new GpuUploadJobs.Key(22, 3, 0, token);
        require(jobs.uploadAsync(cancel, 22, 2, 20, () -> 32, id -> null) == 0, "Cancel fixture was ready");
        jobs.cancelPending(22, GpuUploadJobs.BUILDING);
        jobs.cancelPending(22, GpuUploadJobs.BUILDING);
        require(released.stream().filter(id -> id == 32).count() == 1 && jobs.pending() == 0,
                "Async cancellation leaked or repeated native retirement");
        System.out.println("PASS jobs kinds=6 dedup=6 pending=1 stale=1 releaseAfterAdopt=1 failureRetry=1 mismatch=1 rejectedRetry=2");
        System.out.println("PASS async submit=1 switched=1 pending=1 method=2 cancelOnce=1");
    }
    private static GpuUploadJobs.Allocation allocation(long id) {
        return new GpuUploadJobs.Allocation(new long[]{id,0,id,0,20,0,0,0,1,0}, 20);
    }
}
