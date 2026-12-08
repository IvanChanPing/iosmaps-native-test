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
        System.out.println("PASS methods=5 frames=" + tuples + " bytesPer3s=" + bytes
                + " recordNanos=" + recordNanos + " overflowDropped=76 concurrentFrames=" + total);
    }
}
