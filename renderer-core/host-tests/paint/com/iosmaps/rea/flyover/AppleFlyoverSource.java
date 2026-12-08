package com.iosmaps.rea.flyover;
/** Purpose: type-only host adapter for the unrelated Kotlin satellite signer.
 * Invocation: host javac of NativeTileClient; never packaged or called by paint tests.
 * Contract: refuses execution; no fake signature or network request is produced. */
public final class AppleFlyoverSource {
    public static final class Cdn {
        public static String sign(String url,String token,java.security.SecureRandom random) {
            throw new UnsupportedOperationException("Satellite signing is outside the host paint test");
        }
    }
}
