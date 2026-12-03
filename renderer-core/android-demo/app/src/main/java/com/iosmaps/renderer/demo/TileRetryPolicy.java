package com.iosmaps.renderer.demo;

/** Purpose: bound repeated base/parent failures without treating missing names as missing geometry.
 * Invocation: TileStore and NativeTileClient, once per failed resource attempt.
 * Contract: monotonic deadlines; retain the host's existing 10s first retry, then exponential
 * backoff capped at 60s. A server Retry-After can extend that deadline. Success removes state.
 * Verification: host policy checks; real Android/network recovery remains pending. */
final class TileRetryPolicy {
    static final long FIRST_RETRY_MS = 10_000;
    static final long MAX_RETRY_MS = 60_000;
    final int attempts;
    final long until;

    TileRetryPolicy(TileRetryPolicy previous, long now, long retryAfter) {
        attempts = previous == null ? 1 : Math.min(7, previous.attempts + 1);
        long delay = Math.min(MAX_RETRY_MS, FIRST_RETRY_MS << Math.min(3, attempts - 1));
        delay = Math.max(delay, retryAfter);
        until = delay > Long.MAX_VALUE - now ? Long.MAX_VALUE : now + delay;
    }

    static long now() { return java.util.concurrent.TimeUnit.NANOSECONDS.toMillis(System.nanoTime()); }
}
