package com.iosmaps.renderer.demo;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

/** Purpose: exercise the production callback/worker protocol without Android replacements.
 * Invocation: host javac/java with VulkanSurfaceOwner. Contract: latches hold the fake native
 * present/retirement calls; timed assertions prove callbacks cannot escape while held. No
 * sleeps, fabricated map inputs or substituted lifecycle implementation. Verification: checks
 * unsolicited wait, interruption, async retirement, redraw, stale epoch and stopped worker.
 */
public final class VerifyVulkanSurfaceOwner {
    private static void require(boolean value, String message) { if (!value) throw new AssertionError(message); }
    private static void await(CountDownLatch latch, String message) throws InterruptedException {
        require(latch.await(3, TimeUnit.SECONDS), message);
    }
    private static void hold(CountDownLatch latch) {
        try { await(latch, "held operation never released"); }
        catch (InterruptedException error) { throw new AssertionError(error); }
    }
    private static void stop(VulkanSurfaceOwner<String> owner) throws InterruptedException {
        CountDownLatch done = new CountDownLatch(1); owner.retire(done::countDown); await(done, "retirement stranded");
    }
    private static class Session implements VulkanSurfaceOwner.Session {
        final AtomicInteger draws = new AtomicInteger(), closes = new AtomicInteger();
        @Override public int start(int w, int h) { return 0; }
        @Override public int draw(int w, int h) { draws.incrementAndGet(); return 0; }
        @Override public boolean close() { closes.incrementAndGet(); return true; }
    }
    public static void main(String[] args) throws Exception {
        AtomicReference<String> error = new AtomicReference<>();
        // Hold actual work past the test deadline, then hold retirement separately. The
        // callback must survive interruption and neither point may release the surface.
        CountDownLatch drawing = new CountDownLatch(1), releaseDraw = new CountDownLatch(1);
        CountDownLatch closing = new CountDownLatch(1), releaseClose = new CountDownLatch(1);
        CountDownLatch destroyed = new CountDownLatch(1), destroyStarted = new CountDownLatch(1);
        AtomicBoolean interrupted = new AtomicBoolean();
        AtomicInteger first = new AtomicInteger();
        Session held = new Session() {
            @Override public int draw(int w, int h) { drawing.countDown(); hold(releaseDraw); return super.draw(w, h); }
            @Override public boolean close() {
                if (closes.incrementAndGet() == 1) return false;
                closing.countDown(); hold(releaseClose); return true;
            }
        };
        VulkanSurfaceOwner<String> owner = new VulkanSurfaceOwner<>((s, e) -> held, error::set, first::incrementAndGet);
        owner.size(640, 480); owner.surface("first"); await(drawing, "no initial frame");
        Thread destroy = new Thread(() -> {
            destroyStarted.countDown(); owner.surfaceDestroyed();
            interrupted.set(Thread.currentThread().isInterrupted()); destroyed.countDown();
        });
        destroy.start(); await(destroyStarted, "no destroy caller");
        require(!destroyed.await(20, TimeUnit.MILLISECONDS), "callback returned during present");
        destroy.interrupt();
        require(!destroyed.await(20, TimeUnit.MILLISECONDS), "interrupt escaped callback");
        releaseDraw.countDown(); await(closing, "finite close retry lost");
        require(!destroyed.await(20, TimeUnit.MILLISECONDS), "callback returned before retirement");
        releaseClose.countDown(); await(destroyed, "no surface acknowledgement"); destroy.join();
        require(interrupted.get() && first.get() == 0 && held.closes.get() == 2, "interrupt/stale publication/close retry");
        stop(owner);
        CountDownLatch late = new CountDownLatch(2);
        owner.redraw(late::countDown); owner.retire(late::countDown); owner.surfaceDestroyed();
        await(late, "callbacks after stopped worker stranded");

        CountDownLatch deferred = new CountDownLatch(1), finish = new CountDownLatch(2);
        AtomicBoolean ready = new AtomicBoolean();
        Session pending = new Session() {
            @Override public int draw(int w, int h) { draws.incrementAndGet(); deferred.countDown(); return ready.get() ? 0 : 1; }
        };
        VulkanSurfaceOwner<String> redraw = new VulkanSurfaceOwner<>((s, e) -> pending, error::set, () -> {});
        redraw.size(100, 100); redraw.surface("redraw");
        redraw.redraw(finish::countDown); redraw.redraw(finish::countDown);
        await(deferred, "no deferred draw");
        require(!finish.await(20, TimeUnit.MILLISECONDS), "redraw reported before presentation");
        ready.set(true); redraw.request(); await(finish, "redraw callbacks dropped"); stop(redraw);

        CountDownLatch failed = new CountDownLatch(1), failureClosed = new CountDownLatch(1);
        AtomicInteger created = new AtomicInteger();
        VulkanSurfaceOwner<String> fatal = new VulkanSurfaceOwner<>((s, e) -> {
            created.incrementAndGet(); return new Session() {
                @Override public int start(int w, int h) { return 4; }
                @Override public boolean close() { failureClosed.countDown(); return true; }
            };
        }, message -> failed.countDown(), () -> { throw new AssertionError("fatal first frame"); });
        fatal.size(1, 1); fatal.surface("fatal"); await(failed, "fatal not reported");
        await(failureClosed, "fatal owner not retired"); fatal.request(); stop(fatal);
        require(created.get() == 1, "fatal retried without explicit new owner");

        CountDownLatch oldDraw = new CountDownLatch(1), oldRelease = new CountDownLatch(1), replacement = new CountDownLatch(1);
        AtomicBoolean oldClosed = new AtomicBoolean();
        AtomicInteger replacements = new AtomicInteger();
        VulkanSurfaceOwner<String> epochs = new VulkanSurfaceOwner<>((s, e) -> {
            if (replacements.getAndIncrement() == 0) return new Session() {
                @Override public int draw(int w, int h) { oldDraw.countDown(); hold(oldRelease); return 0; }
                @Override public boolean close() { oldClosed.set(true); return true; }
            };
            require(oldClosed.get(), "replacement before old owner retirement");
            return new Session();
        }, error::set, replacement::countDown);
        epochs.size(5, 5); epochs.surface("old"); await(oldDraw, "old frame missing");
        epochs.pause(true); epochs.pause(false); epochs.surface("new"); oldRelease.countDown();
        await(replacement, "replacement did not draw"); stop(epochs);
        require(replacements.get() == 2, "extra generation owners");

        AtomicInteger tries = new AtomicInteger(); CountDownLatch initialized = new CountDownLatch(1);
        VulkanSurfaceOwner<String> retry = new VulkanSurfaceOwner<>((s, e) -> new Session() {
            @Override public int start(int w, int h) { return tries.getAndIncrement() == 0 ? 1 : 0; }
        }, error::set, initialized::countDown);
        retry.size(2, 2); retry.surface("retry"); await(initialized, "deferred initialization never restarted"); stop(retry);
        require(tries.get() == 2, "initialization retry count");
        CountDownLatch zero = new CountDownLatch(1);
        VulkanSurfaceOwner<String> empty = new VulkanSurfaceOwner<>((s, e) -> { throw new AssertionError("zero extent created session"); }, error::set, () -> {});
        empty.surface("zero"); empty.redraw(zero::countDown); await(zero, "zero extent callback"); stop(empty);
        require(error.get() == null, "unexpected failure " + error.get());
        System.out.println("VULKAN_SURFACE_OWNER_PASS cases=6 wait interruption finite_retirement redraw stale_epoch init_retry stopped_worker zero_extent");
    }
}
