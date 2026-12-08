package com.iosmaps.renderer.demo;

import java.util.HashMap;
import java.util.Map;
import java.util.function.Consumer;
import java.util.function.LongConsumer;
import java.util.function.LongFunction;
import java.util.function.LongSupplier;
import java.util.function.Supplier;

/** Purpose: one geometry submission/adoption/retirement authority for every family.
 * Invocation: NativeGpuRenderer's budgeted upload helpers, eviction and context loss.
 * Contract: render-owner confined. Keys retain identity tokens, never geometry arrays.
 * A job captures context/content/preference; selection changes do not cancel it.
 * Pending is distinct from resident. Only complete ready descriptors publish IDs.
 * Current owns dedicated buffers; ordinary slices publish synchronously and coherent
 * slices publish after a bounded CPU copy. Explicit cancellation covers pending IDs.
 * Lifecycle records retain the actual buffer names/bases/lengths for offset auditing.
 * Verification: verify_gpu_upload exercises deduplication, stale completion, source
 * lifetime ordering, retirement and preference changes with the production owner.
 */
final class GpuUploadJobs {
    static final int PATH = 0, BUILDING = 1, TERRAIN = 2, DETAILED = 3, TREE_MESH = 4, TREE_INSTANCES = 5;
    enum State { RESERVED, FILLING, SUBMITTED, READY, ADOPTED, RETIRED }

    static final class Key {
        final long tile;
        final int kind;
        final Object resource, content;
        Key(long tile, int kind, Object resource, Object content) {
            this.tile = tile; this.kind = kind; this.resource = resource; this.content = content;
        }
        @Override public int hashCode() {
            return Long.hashCode(tile) * 31 + kind * 17 + resource.hashCode() + System.identityHashCode(content);
        }
        @Override public boolean equals(Object other) {
            if (!(other instanceof Key)) return false;
            Key k = (Key) other;
            return tile == k.tile && kind == k.kind && resource.equals(k.resource) && content == k.content;
        }
    }

    /** Purpose: retain the actual buffer owner and bases rather than a mutable selected backend.
     * Invocation: validated JNI describeAllocation response after full native upload.
     * Contract: arrays are copied into final fields, never exposed as mutable job state.
     * Expected bytes are an estimate; native lengths own accounting after readiness.
     * Verification: malformed descriptor rejection and estimate mismatch adoption in host tests.
     */
    static final class Allocation {
        final long id, vertexName, vertexBase, vertexBytes, indexName, indexBase, indexBytes, vertexRevision, indexRevision;
        final int backend;
        Allocation(long[] a, long bytes) {
            if (a == null || a.length != 10 || a[0] <= 0 || a[1] < 0 || a[1] > 2 || a[2] < 0 || a[3] < 0
                    || a[4] < 0 || a[5] < 0 || a[6] < 0 || a[7] < 0 || a[8] < 0 || a[9] < 0
                    || (a[1] == 0 && (a[3] != 0 || a[6] != 0))
                    || a[4] > Long.MAX_VALUE - a[7]
                    || (a[4] > 0 && a[2] == 0) || (a[7] > 0 && a[5] == 0))
                throw new IllegalArgumentException("Invalid ready geometry allocation");
            id = a[0]; backend = (int) a[1]; vertexName = a[2]; vertexBase = a[3]; vertexBytes = a[4];
            indexName = a[5]; indexBase = a[6]; indexBytes = a[7]; vertexRevision = a[8]; indexRevision = a[9];
        }
    }

    static final class Job {
        final Key key;
        final long context, revision, number, started, expectedBytes;
        long bytes;
        final int requested;
        State state = State.RESERVED;
        Allocation allocation;
        long nativeId;
        int submittedBackend = -1;
        Job(Key key, long context, long revision, int requested, long bytes, long number) {
            this.key = key; this.context = context; this.revision = revision;
            this.requested = requested; this.bytes = bytes; expectedBytes = bytes;
            this.number = number; started = System.nanoTime();
        }
    }

    private final Map<Key, Job> jobs = new HashMap<>();
    private final Map<Long, Job> residents = new HashMap<>();
    private final Consumer<String> log;
    private final LongConsumer release;
    private long context, next, liveBytes;
    GpuUploadJobs(Consumer<String> log, LongConsumer release) { this.log = log; this.release = release; }

    Job reserve(Key key, long revision, int requested, long bytes) {
        if (bytes < 0) throw new IllegalArgumentException("Negative geometry size");
        Job old = jobs.get(key);
        if (old != null) return old;
        Job job = new Job(key, context, revision, requested, bytes, ++next);
        jobs.put(key, job);
        return job;
    }

    /** Purpose: accept authoritative native lengths without stopping the render loop.
     * Invocation: submitted completion, on the render owner.
     * Contract: rejected same-generation results release once; obsolete jobs are removed
     * by identity so a replacement survives. Lost generations never delete new GL names.
     * Verification: mismatch, replacement and context-change-during-fill host tests.
     */
    boolean ready(Job job, Allocation allocation) {
        if (job.context != context || jobs.get(job.key) != job) {
            // A destroyed generation owns no usable GL names in the new context.
            // Same-generation obsolete results still need explicit retirement.
            if (job.context == context) release.accept(allocation.id);
            jobs.remove(job.key, job); job.state = State.RETIRED;
            event(job, "rejected");
            return false;
        }
        if (job.state != State.SUBMITTED) throw new IllegalStateException("Completion without submission");
        long actual = allocation.vertexBytes + allocation.indexBytes;
        if (actual != job.expectedBytes)
            log.accept("guMismatch v=1 c=" + job.context + " j=" + job.number + " kind=" + job.key.kind
                    + " expected=" + job.expectedBytes + " actual=" + actual + " action=adopt-native");
        job.bytes = actual;
        job.allocation = allocation; job.state = State.READY;
        return true;
    }

    long adopt(Job job) {
        if (job.context != context || jobs.get(job.key) != job || job.state != State.READY) return 0;
        if (residents.containsKey(job.allocation.id)) throw new IllegalStateException("Duplicate geometry ID");
        residents.put(job.allocation.id, job); liveBytes += job.bytes;
        job.state = State.ADOPTED;
        event(job, "submit,ready,adopt");
        return job.allocation.id;
    }

    long upload(Key key, long revision, int requested, long bytes, Supplier<Allocation> fill) {
        Job job = reserve(key, revision, requested, bytes);
        if (job.state == State.ADOPTED) return job.allocation.id;
        if (job.state != State.RESERVED) return 0; // accepted work is pending, not another submission
        job.state = State.FILLING;
        Allocation allocation = null;
        try {
            allocation = fill.get();
            job.state = State.SUBMITTED;
            return ready(job, allocation) ? adopt(job) : 0;
        } catch (RuntimeException error) {
            if (allocation != null && job.context == context && !residents.containsKey(allocation.id)) release.accept(allocation.id);
            jobs.remove(key, job); job.state = State.RETIRED;
            event(job, "failed");
            throw error;
        }
    }

    /** Purpose: submit once and poll immutable native completion across frames.
     * Invocation: every production geometry family; legacy synchronous host API stays.
     * Contract: null descriptor means pending and preserves captured preference/source.
     * No enqueue-only ID becomes resident. Native poll rolls back an errored item;
     * explicit eviction/content cancellation retires still-pending native ownership.
     * Pending admission is bounded to 32 jobs and 192 MiB of estimated source bytes.
     * Verification: pending/switch/dedup/cancel and full-family host tests.
     */
    long uploadAsync(Key key, long revision, int requested, long bytes, LongSupplier submit, LongFunction<Allocation> poll) {
        Job job = jobs.get(key);
        if (job == null) {
            long pendingBytes = 0;
            for (Job value : jobs.values()) if (value.state != State.ADOPTED) pendingBytes += value.bytes;
            if (pending() >= 32 || bytes > (192L << 20) - pendingBytes) return 0;
            job = reserve(key, revision, requested, bytes);
        }
        if (job.state == State.ADOPTED) return job.allocation.id;
        try {
            if (job.state == State.RESERVED) {
                job.state = State.FILLING;
                job.nativeId = submit.getAsLong(); job.state = State.SUBMITTED;
                event(job, "submit");
            }
            Allocation allocation = poll.apply(job.nativeId);
            if (allocation == null) return 0;
            return ready(job, allocation) ? adopt(job) : 0;
        } catch (RuntimeException error) {
            jobs.remove(key, job); job.state = State.RETIRED; event(job, "failed");
            throw error;
        }
    }

    /** Purpose: central cancellation gate for explicit tile/content/3D removal.
     * Invocation: eviction, leaving 3D or replacing its actual content token.
     * Contract: pending CPU leases retire natively behind writer completion; no
     * selection change or transient missing callback invokes cancellation.
     * Verification: pending cancellation releases exactly once in JVM tests.
     */
    void cancelPending(long tile, int minimumKind) {
        java.util.Iterator<Job> values = jobs.values().iterator();
        while (values.hasNext()) {
            Job job = values.next();
            if (job.key.tile != tile || job.key.kind < minimumKind || job.state == State.ADOPTED) continue;
            if (job.nativeId != 0) release.accept(job.nativeId);
            values.remove(); job.state = State.RETIRED; event(job, "cancel");
        }
    }

    /** Purpose: central explicit terminal gate; absence/timeouts never call it.
     * Invocation: actual eviction/content replacement or confirmed context destruction.
     * Contract: native retirement fences gate both dedicated deletion and pool reuse.
     * Lost-context records make no GL calls. Future writers must be joined before reset.
     * Verification: host retire/lost-context tests; driver lifetime checked separately.
     */
    void retire(long id) {
        Job job = residents.get(id);
        release.accept(id);
        if (job != null) {
            residents.remove(id); jobs.remove(job.key); liveBytes -= job.bytes;
            job.state = State.RETIRED; event(job, "retire");
        }
    }
    void contextLost(long generation) {
        for (Job job : jobs.values()) { job.state = State.RETIRED; event(job, "context-lost"); }
        jobs.clear(); residents.clear(); liveBytes = 0; context = generation;
    }
    long liveBytes() { return liveBytes; }
    long bytes(long id) { Job job = residents.get(id); return job == null ? 0 : job.bytes; }
    int backend(long id) { return residents.get(id).allocation.backend; }
    int backendFor(Key key) { Job job = jobs.get(key); return job == null ? -1 : job.submittedBackend; }
    void submitting(Key key, int backend) { jobs.get(key).submittedBackend = backend; }
    boolean adopted(long id) { return residents.containsKey(id); }
    int pending() { return jobs.size() - residents.size(); }
    private void event(Job job, String state) {
        log.accept("guJob v=1 c=" + job.context + " rev=" + job.revision + " j=" + job.number
                + " tile=" + job.key.tile + " kind=" + job.key.kind + " bytes=" + job.bytes
                + " content=" + System.identityHashCode(job.key.content)
                + " requested=" + job.requested + " method=" + (job.allocation == null ? job.submittedBackend : job.allocation.backend) + " states=" + state
                + (job.allocation == null ? "" : " vertex=" + job.allocation.vertexName + "/" + job.allocation.vertexBase
                        + "/" + job.allocation.vertexBytes + " index=" + job.allocation.indexName + "/"
                        + job.allocation.indexBase + "/" + job.allocation.indexBytes)
                + " startNs=" + job.started + " endNs=" + System.nanoTime());
    }
}
