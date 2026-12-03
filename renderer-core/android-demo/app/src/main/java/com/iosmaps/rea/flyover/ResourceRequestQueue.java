package com.iosmaps.rea.flyover;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.Callable;
import java.util.concurrent.CancellationException;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.Future;
import java.util.concurrent.FutureTask;
import java.util.concurrent.PriorityBlockingQueue;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ThreadFactory;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/**
 * Purpose: compare FIFO fetching with the recovered iOS resource-demand mechanism.
 * Invocation: AppleFlyoverSource uses submit for Current and acquire for iOS-style queue.
 * Contract: both modes share one fixed worker budget. Resource leases deduplicate exact
 * identities and use the unsigned maximum client priority; waiting work is removed before
 * its priority changes and reinserted afterward. FIFO breaks equal-priority ties. Running
 * HTTP calls are never restarted or claimed to support Apple's transport reprioritization.
 * Completed values live only while a caller holds a lease; zero-client running work stays
 * discoverable until completion. Fetch callables run outside the metadata monitor.
 * Verification: standalone host JVM concurrency tests; Android integration/UI unbuilt.
 */
public final class ResourceRequestQueue<V> {
    private interface Ordered {
        int priority();
        long sequence();
    }
    private final Map<String, Work> resources = new HashMap<>();
    private final Set<Work> outstanding = new HashSet<>();
    private final ThreadPoolExecutor executor;
    private Map<String, Integer> plan;
    private long nextSequence, shared, reprioritized, cancelled;
    private boolean closed;

    public ResourceRequestQueue(int workers, ThreadFactory threads) {
        if (workers < 1) throw new IllegalArgumentException("workers must be positive");
        PriorityBlockingQueue<Runnable> waiting = new PriorityBlockingQueue<>(64, (a, b) -> {
            Ordered left = (Ordered) a, right = (Ordered) b;
            int order = Integer.compareUnsigned(right.priority(), left.priority());
            return order != 0 ? order : Long.compare(left.sequence(), right.sequence());
        });
        executor = new ThreadPoolExecutor(workers, workers, 0L, TimeUnit.MILLISECONDS, waiting, threads);
    }

    private final class Work extends FutureTask<V> implements Ordered {
        final String key;
        final long sequence = nextSequence++;
        final IdentityHashMap<Lease, Integer> clients = new IdentityHashMap<>();
        volatile int priority;
        boolean started;
        Work(String key, int priority, Callable<V> fetch) {
            super(fetch);
            this.key = key;
            this.priority = priority;
        }
        @Override public int priority() { return priority; }
        @Override public long sequence() { return sequence; }
        @Override public void run() {
            synchronized (ResourceRequestQueue.this) {
                if (isCancelled()) return;
                started = true;
            }
            super.run();
        }
        @Override protected void done() {
            synchronized (ResourceRequestQueue.this) {
                outstanding.remove(this);
                if (key != null && clients.isEmpty()) resources.remove(key, this);
            }
        }
    }

    /** Purpose: retain one caller's demand without giving it ownership of shared cancellation.
     * Invocation: acquire, then get and close in AppleFlyoverSource's finally.
     * Contract: close is idempotent; another client's lease keeps the fetch alive. */
    public final class Lease implements AutoCloseable {
        private final Work work;
        private final String client;
        private boolean released;
        private Lease(Work work, String client) { this.work = work; this.client = client; }
        public V get() throws InterruptedException, ExecutionException { return work.get(); }
        @Override public void close() {
            synchronized (ResourceRequestQueue.this) {
                if (released) return;
                released = true;
                work.clients.remove(this);
                refresh(work);
            }
        }
    }

    /** Current mode: individual FIFO futures, without resource sharing or demand updates. */
    public synchronized Future<V> submit(Callable<V> fetch) {
        checkOpen();
        Work work = new Work(null, 0, fetch);
        enqueue(work);
        return work;
    }

    /** Purpose: acquire exact resource identity with the latest plan's demand.
     * Contract: a stale client is rejected before queueing; the fetch Callable must be
     * equivalent for all callers of the same key, including data version and format. */
    public synchronized Lease acquire(String key, String client, int priority, Callable<V> fetch) {
        checkOpen();
        if (plan != null) {
            Integer current = plan.get(client);
            if (current == null) throw new CancellationException("resource left the latest plan");
            priority = current;
        }
        Work work = resources.get(key);
        boolean created = work == null;
        if (created) {
            work = new Work(key, priority, fetch);
            resources.put(key, work);
        } else shared++;
        Lease lease = new Lease(work, client);
        work.clients.put(lease, priority);
        if (created) {
            try { enqueue(work); }
            catch (RejectedExecutionException error) {
                work.clients.clear(); resources.remove(key, work); throw error;
            }
        } else refresh(work);
        return lease;
    }

    /** Purpose: apply one complete camera/pressure plan to resource demand.
     * Invocation: LiveFlyover's existing state-lock publication, outside network/GL work.
     * Contract: removes stale leases, cancels only waiting zero-client tasks, and never
     * changes a queued comparison key without first removing it from the heap. */
    public synchronized void updateClients(Map<String, Integer> priorities) {
        if (closed || priorities.equals(plan)) return;
        plan = new HashMap<>(priorities);
        for (Work work : new ArrayList<>(resources.values())) {
            Iterator<Map.Entry<Lease, Integer>> clients = work.clients.entrySet().iterator();
            while (clients.hasNext()) {
                Map.Entry<Lease, Integer> entry = clients.next();
                Integer priority = plan.get(entry.getKey().client);
                if (priority == null) { entry.getKey().released = true; clients.remove(); }
                else entry.setValue(priority);
            }
            refresh(work);
        }
    }

    private void refresh(Work work) {
        if (work.clients.isEmpty()) {
            if (!work.started && executor.remove(work)) {
                cancelled++; work.cancel(false);
            }
            if (work.isDone()) resources.remove(work.key, work);
            return;
        }
        int maximum = 0;
        for (int value : work.clients.values())
            if (Integer.compareUnsigned(value, maximum) > 0) maximum = value;
        if (maximum == work.priority) return;
        boolean waiting = executor.remove(work);
        work.priority = maximum;
        reprioritized++;
        if (waiting) executor.execute(work);
    }
    private void enqueue(Work work) {
        outstanding.add(work);
        try { executor.execute(work); }
        catch (RejectedExecutionException error) { outstanding.remove(work); work.cancel(false); throw error; }
    }
    private void checkOpen() {
        if (closed) throw new RejectedExecutionException("resource queue is closed");
    }
    /** Numeric-only metadata for the existing auto-uploaded Flyover frame summary. */
    public synchronized String statsLine() {
        return "resourceQueued=" + executor.getQueue().size() + " resourceTracked=" + resources.size()
                + " resourceShared=" + shared + " resourceReprioritized=" + reprioritized
                + " resourceCancelled=" + cancelled;
    }
    /** No join: called during view shutdown; cancellation releases every waiting Future.get. */
    public synchronized void shutdown() {
        if (closed) return;
        closed = true;
        executor.shutdownNow();
        for (Work work : new ArrayList<>(outstanding)) work.cancel(true);
        resources.clear();
    }
}
