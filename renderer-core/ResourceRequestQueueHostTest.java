import com.iosmaps.rea.flyover.ResourceRequestQueue;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CancellationException;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.Future;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/** Purpose: exercise the actual resource scheduler with deterministic thread coordination.
 * Invocation: host javac/java against ResourceRequestQueue.java; no Android SDK or APK build.
 * Contract: latches hold the worker while tests change pending demand. Test identifiers
 * exercise generic scheduling only; they are not substitute map/performance/UI evidence.
 * Verification: run main; every assertion has a bounded wait, no polling or timing sleeps. */
public final class ResourceRequestQueueHostTest {
    private static void check(boolean value, String message) {
        if (!value) throw new AssertionError(message);
    }
    private static void await(CountDownLatch latch) throws InterruptedException {
        check(latch.await(5, TimeUnit.SECONDS), "worker coordination timed out");
    }
    private static ResourceRequestQueue<String> queue() {
        return new ResourceRequestQueue<>(1, runnable -> {
            Thread worker = new Thread(runnable, "resource-queue-host-test");
            worker.setDaemon(true);
            return worker;
        });
    }
    private static Future<String> block(ResourceRequestQueue<String> queue, CountDownLatch release) throws Exception {
        CountDownLatch started = new CountDownLatch(1);
        Future<String> future = queue.submit(() -> { started.countDown(); await(release); return "block"; });
        await(started);
        return future;
    }
    private static void fifo() throws Exception {
        ResourceRequestQueue<String> queue = queue(); CountDownLatch release = new CountDownLatch(1);
        try {
            Future<String> blocked = block(queue, release);
            List<String> order = Collections.synchronizedList(new ArrayList<>());
            Future<String> a = queue.submit(() -> { order.add("a"); return "a"; });
            Future<String> b = queue.submit(() -> { order.add("b"); return "b"; });
            release.countDown(); blocked.get(5, TimeUnit.SECONDS); a.get(5, TimeUnit.SECONDS); b.get(5, TimeUnit.SECONDS);
            check(order.equals(List.of("a", "b")), "Current mode must preserve FIFO");
        } finally { release.countDown(); queue.shutdown(); }
        System.out.println("PASS current FIFO");
    }
    private static void priorityAndSharing() throws Exception {
        ResourceRequestQueue<String> queue = queue(); CountDownLatch release = new CountDownLatch(1);
        try {
            Future<String> blocked = block(queue, release);
            List<String> order = Collections.synchronizedList(new ArrayList<>()); AtomicInteger fetches = new AtomicInteger();
            var low = queue.acquire("shared-version1", "low", 1, () -> { fetches.incrementAndGet(); order.add("shared"); return "same"; });
            var middle = queue.acquire("other", "middle", 5, () -> { order.add("middle"); return "middle"; });
            var high = queue.acquire("shared-version1", "high", 9, () -> { throw new AssertionError("duplicate fetch"); });
            release.countDown(); blocked.get(5, TimeUnit.SECONDS);
            check(low.get().equals(high.get()), "shared clients must get the same value"); middle.get();
            check(fetches.get() == 1, "one fetch per identity");
            check(order.equals(List.of("shared", "middle")), "maximum client priority must win");
            low.close(); low.close(); high.close(); middle.close();
            check(queue.statsLine().contains("resourceTracked=0"), "last completed lease must release retained value");
        } finally { release.countDown(); queue.shutdown(); }
        System.out.println("PASS shared resource and maximum demand");
    }
    private static void reprioritize() throws Exception {
        ResourceRequestQueue<String> queue = queue(); CountDownLatch release = new CountDownLatch(1);
        try {
            Future<String> blocked = block(queue, release); List<String> order = Collections.synchronizedList(new ArrayList<>());
            var a = queue.acquire("a", "a", 1, () -> { order.add("a"); return "a"; });
            var b = queue.acquire("b", "b", 9, () -> { order.add("b"); return "b"; });
            queue.updateClients(Map.of("a", 20, "b", 9));
            release.countDown(); blocked.get(5, TimeUnit.SECONDS); a.get(); b.get();
            check(order.equals(List.of("a", "b")), "camera demand must reorder waiting work");
            a.close(); b.close();
        } finally { release.countDown(); queue.shutdown(); }
        System.out.println("PASS waiting reprioritization");
    }
    private static void staleAndRelease() throws Exception {
        ResourceRequestQueue<String> queue = queue(); CountDownLatch release = new CountDownLatch(1);
        try {
            Future<String> blocked = block(queue, release); AtomicInteger unwanted = new AtomicInteger();
            var stale = queue.acquire("stale", "gone", 9, () -> { unwanted.incrementAndGet(); return "bad"; });
            var retained = queue.acquire("retained", "kept", 1, () -> "kept");
            queue.updateClients(Map.of("kept", 1));
            try { stale.get(); throw new AssertionError("stale future was not cancelled"); }
            catch (CancellationException expected) { }
            try { queue.acquire("late", "gone", 10, () -> "bad"); throw new AssertionError("stale acquire accepted"); }
            catch (CancellationException expected) { }
            retained.close();
            try { retained.get(); throw new AssertionError("last waiting lease was not cancelled"); }
            catch (CancellationException expected) { }
            release.countDown(); blocked.get(5, TimeUnit.SECONDS);
            check(unwanted.get() == 0, "stale waiting IO must never run");
            stale.close();
        } finally { release.countDown(); queue.shutdown(); }
        System.out.println("PASS stale demand and last-client cancellation");
    }
    private static void runningShare() throws Exception {
        ResourceRequestQueue<String> queue = queue(); CountDownLatch release = new CountDownLatch(1);
        try {
            CountDownLatch started = new CountDownLatch(1); AtomicInteger count = new AtomicInteger();
            var first = queue.acquire("running", "old", 2, () -> { count.incrementAndGet(); started.countDown(); await(release); return "result"; });
            await(started); first.close();
            var next = queue.acquire("running", "new", 7, () -> { throw new AssertionError("running IO duplicated"); });
            release.countDown(); check(next.get().equals("result") && count.get() == 1, "running identity must survive zero-client handover");
            next.close();
        } finally { release.countDown(); queue.shutdown(); }
        System.out.println("PASS running zero-client handover");
    }
    private static void shutdown() throws Exception {
        ResourceRequestQueue<String> queue = queue(); CountDownLatch release = new CountDownLatch(1);
        try {
            Future<String> running = block(queue, release);
            Future<String> waiting = queue.submit(() -> "never");
            var resource = queue.acquire("pending", "client", 5, () -> "never");
            queue.shutdown();
            try { waiting.get(5, TimeUnit.SECONDS); throw new AssertionError("waiting FIFO future not cancelled"); }
            catch (CancellationException expected) { }
            try { resource.get(); throw new AssertionError("waiting resource future not cancelled"); }
            catch (CancellationException expected) { }
            try { queue.submit(() -> "late"); throw new AssertionError("submission after shutdown accepted"); }
            catch (RejectedExecutionException expected) { }
            try { running.get(5, TimeUnit.SECONDS); }
            catch (CancellationException | ExecutionException expected) { }
            resource.close();
        } finally { release.countDown(); queue.shutdown(); }
        System.out.println("PASS shutdown releases waiters");
    }
    public static void main(String[] args) throws Exception {
        fifo(); priorityAndSharing(); reprioritize(); staleAndRelease(); runningShare(); shutdown();
        System.out.println("6/6 host concurrency cases passed");
    }
}
