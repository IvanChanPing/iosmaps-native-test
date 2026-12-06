package com.iosmaps.renderer.demo;

import android.net.Network;

import java.net.InetAddress;
import java.net.UnknownHostException;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.TimeUnit;

/**
 * BoxNet — HTTP client for the box services (log collector, nav voice relay) that survives the phone failing to look up
 * the box's name (user 2026-12-06: "Map log upload failed: UnknownHostException: Unable to resolve host
 * 204-168-163-118.sslip.io"; the phone log had 145 such failures while public DNS answered fine).
 *
 * How: an sslip.io name carries its own address (204-168-163-118.sslip.io = 204.168.163.118). The OkHttp Dns hook first
 * asks the normal resolver (the bound Network's, when given); only when that fails does it return that address, created
 * with InetAddress.getByAddress(host, ip) so the URL, TLS SNI and certificate check still use the name. Names that are
 * not sslip.io keep the normal failure.
 * Shared pieces: one base OkHttpClient; per-network variants come from newBuilder() so they share its connection pool and
 * dispatcher. Every fallback is counted (fallbacks()) so callers can report it in their logs.
 * Status: compile-checked on the box; phone UNVERIFIED.
 */
final class BoxNet {
    private BoxNet() { }

    private static final okhttp3.OkHttpClient BASE = new okhttp3.OkHttpClient.Builder()
            .connectTimeout(10, TimeUnit.SECONDS).readTimeout(10, TimeUnit.SECONDS).build();
    private static volatile int fallbacks;

    /** Times the sslip.io address fallback was used since the app started. */
    static int fallbacks() { return fallbacks; }

    /** Client whose sockets and lookups go over {@code network} (null = default route), with the given read timeout. */
    static okhttp3.OkHttpClient client(Network network, long readTimeoutMs) {
        okhttp3.OkHttpClient.Builder b = BASE.newBuilder().readTimeout(readTimeoutMs, TimeUnit.MILLISECONDS)
                .dns(host -> lookup(host, network));
        if (network != null) b.socketFactory(network.getSocketFactory());
        return b.build();
    }

    static List<InetAddress> lookup(String host, Network network) throws UnknownHostException {
        try {
            return Arrays.asList(network != null ? network.getAllByName(host) : InetAddress.getAllByName(host));
        } catch (UnknownHostException e) {
            InetAddress ip = sslipAddress(host);
            if (ip == null) throw e;
            fallbacks++;
            return Collections.singletonList(ip);
        }
    }

    /** "a-b-c-d.sslip.io" -> a.b.c.d (keeping the name for TLS); null for any other name. */
    static InetAddress sslipAddress(String host) {
        if (host == null || !host.endsWith(".sslip.io")) return null;
        String[] p = host.substring(0, host.length() - ".sslip.io".length()).split("-");
        if (p.length != 4) return null;
        byte[] b = new byte[4];
        try {
            for (int i = 0; i < 4; i++) {
                int v = Integer.parseInt(p[i]);
                if (v < 0 || v > 255) return null;
                b[i] = (byte) v;
            }
            return InetAddress.getByAddress(host, b);
        } catch (NumberFormatException | UnknownHostException e) {
            return null;
        }
    }
}
