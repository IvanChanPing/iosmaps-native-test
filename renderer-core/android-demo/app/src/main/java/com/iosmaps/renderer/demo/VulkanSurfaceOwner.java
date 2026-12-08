package com.iosmaps.renderer.demo;

import java.util.ArrayList;
import java.util.function.Consumer;

/** Purpose: serialize diagnostic WSI work and acknowledge surface retirement before callback return.
 * Invocation: VulkanMapSurface callbacks; host tests inject the same Session boundary.
 * Contract: one worker owns every session. Epoch changes cancel future publication, never an
 * executing native call. Only surfaceDestroyed waits on UI, without a deadline (Android's
 * SurfaceHolder contract). Intentional retirement uses completion callbacks. Interrupts cannot
 * release the surface early. Native finite waits retry after one 16 ms display interval;
 * stationary surfaces wait for a request. Retirement errors retain ownership and report once.
 * Redraw callbacks complete after presentation request or after suspension/retirement is observed,
 * including callbacks arriving after worker shutdown. No Android objects are required here.
 * Verification: VerifyVulkanSurfaceOwner exercises stalls, retries, epochs and callback ordering.
 */
final class VulkanSurfaceOwner<S> {
    interface Session {
        int start(int width, int height);
        int draw(int width, int height);
        boolean close();
    }
    interface Factory<S> { Session create(S surface, long epoch); }
    private static final long RETRY_MS = 16;
    private final Object gate = new Object();
    private final Factory<S> factory;
    private final Consumer<String> failure;
    private final Runnable firstPresent;
    private final ArrayList<Runnable> redraws = new ArrayList<>(), completions = new ArrayList<>();
    private S surface;
    private long epoch, acknowledged;
    private int width, height;
    private boolean paused, retired, stopped, dirty, failed;

    VulkanSurfaceOwner(Factory<S> factory, Consumer<String> failure, Runnable firstPresent) {
        this.factory = factory; this.failure = failure; this.firstPresent = firstPresent;
        Thread worker = new Thread(this::run, "map-vulkan-clear");
        worker.setDaemon(true); worker.start();
    }
    void surface(S value) {
        synchronized (gate) {
            if (retired) return;
            surface = value; epoch++; dirty = true; gate.notifyAll();
        }
    }
    void size(int w, int h) {
        synchronized (gate) { width = w; height = h; dirty = true; gate.notifyAll(); }
    }
    void request() { synchronized (gate) { if (!retired) { dirty = true; gate.notifyAll(); } } }
    void pause(boolean value) {
        synchronized (gate) { paused = value; epoch++; dirty = !value; gate.notifyAll(); }
    }
    void redraw(Runnable completion) {
        synchronized (gate) {
            if (!stopped) { redraws.add(completion); dirty = true; gate.notifyAll(); return; }
        }
        completion.run();
    }
    void retire(Runnable completion) {
        synchronized (gate) {
            if (!stopped) {
                completions.add(completion); retired = true; surface = null; epoch++;
                dirty = false; gate.notifyAll(); return;
            }
        }
        completion.run();
    }
    /** Purpose: implement Android's unsolicited destruction acknowledgement, not cancellation.
     * Invocation: SurfaceHolder.surfaceDestroyed. Contract: return only after old native access
     * and retirement finish; restore interruption after acknowledgement. A stopped worker is
     * already quiescent. Verification: stalled-present test interrupts waiter before release.
     */
    void surfaceDestroyed() {
        boolean interrupted = false;
        synchronized (gate) {
            surface = null; long token = ++epoch; dirty = false; gate.notifyAll();
            while (!stopped && acknowledged < token) {
                try { gate.wait(); } catch (InterruptedException error) { interrupted = true; }
            }
        }
        if (interrupted) Thread.currentThread().interrupt();
    }
    private ArrayList<Runnable> take(ArrayList<Runnable> values) {
        ArrayList<Runnable> result = new ArrayList<>(values); values.clear(); return result;
    }
    private void run() {
        Session session = null;
        long sessionEpoch = -1;
        boolean restart = false, first = false, closeReported = false;
        for (;;) {
            S target = null; int w = 0, h = 0; long token = 0;
            boolean close = false, done = false;
            ArrayList<Runnable> callbacks = new ArrayList<>();
            synchronized (gate) {
                if (session != null && (restart || retired || paused || failed || surface == null || sessionEpoch != epoch)) {
                    close = true;
                } else {
                    if (session == null) { acknowledged = epoch; gate.notifyAll(); }
                    if (retired && session == null) {
                        stopped = true; callbacks.addAll(take(redraws)); callbacks.addAll(take(completions));
                        gate.notifyAll(); done = true;
                    } else if (!paused && !failed && surface != null && width > 0 && height > 0 && dirty) {
                        target = surface; w = width; h = height; token = epoch; dirty = false;
                    } else if (!redraws.isEmpty() && (paused || failed || surface == null || width <= 0 || height <= 0)) {
                        callbacks.addAll(take(redraws));
                    } else {
                        try { gate.wait(); } catch (InterruptedException error) { /* lifecycle uses gate state */ }
                        continue;
                    }
                }
            }
            for (Runnable callback : callbacks) callback.run();
            if (done) return;
            if (close) {
                try {
                    if (session.close()) {
                        session = null; restart = false; first = false; closeReported = false;
                        continue;
                    }
                } catch (LinkageError | RuntimeException error) {
                    if (!closeReported) { closeReported = true; failure.accept("retire_" + error.getClass().getSimpleName()); }
                }
                synchronized (gate) {
                    try { gate.wait(RETRY_MS); } catch (InterruptedException error) { /* retain owner */ }
                }
                continue;
            }
            if (target == null) continue;
            try {
                boolean initializing = session == null;
                if (initializing) { session = factory.create(target, token); sessionEpoch = token; }
                int action = initializing ? session.start(w, h) : session.draw(w, h);
                boolean notifyFirst = false;
                synchronized (gate) {
                    if (token != epoch || retired || paused || surface == null) continue;
                    if (action == 4) failed = true;
                    else if (action == 3) dirty = false; // wait for a valid-surface callback/request
                    else if (initializing || action == 1 || action == 2) {
                        dirty = true;
                        restart = initializing && action != 0;
                    } else {
                        callbacks = take(redraws);
                        if (!first) { first = true; notifyFirst = true; }
                    }
                }
                if (action == 4) failure.accept("native_result");
                if (notifyFirst) firstPresent.run();
                if (!initializing && action == 0) for (Runnable callback : callbacks) callback.run();
                if (action == 1 || action == 2) synchronized (gate) {
                    try { gate.wait(RETRY_MS); } catch (InterruptedException error) { /* recheck epoch */ }
                }
            } catch (LinkageError | RuntimeException error) {
                synchronized (gate) { failed = true; gate.notifyAll(); }
                failure.accept(error.getClass().getSimpleName());
            }
        }
    }
}
