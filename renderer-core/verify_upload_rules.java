package com.iosmaps.renderer.demo;

import com.iosmaps.rea.flyover.FlyoverRules;
import java.lang.reflect.Method;
import java.util.Collections;
import java.util.concurrent.atomic.AtomicInteger;

/** Purpose: check the real rules owner's publication and late-response precedence.
 * Invocation: host JVM with FlyoverRules, Kotlin stdlib and Android API declarations.
 * Contract: no network/cache/UI/Android runtime calls; private apply is invoked with a
 * real immutable Rules value. This does not substitute a JSON parser or phone capture.
 * Verification: default, integral validation, revisions, listener detach and late rules.
 */
public final class verify_upload_rules {
    private static void require(boolean value, String message) {
        if (!value) throw new AssertionError(message);
    }
    public static void main(String[] args) throws Exception {
        FlyoverRules rules = FlyoverRules.INSTANCE;
        require(rules.getUploadSelection().getMethod() == 0, "Default changed");
        AtomicInteger notices = new AtomicInteger();
        Runnable listener = notices::incrementAndGet;
        rules.addUploadListener(listener); rules.addUploadListener(listener);
        Method apply = FlyoverRules.class.getDeclaredMethod("apply", FlyoverRules.Rules.class);
        apply.setAccessible(true);
        FlyoverRules.Rules remote = new FlyoverRules.Rules(1, rules.getDEFAULT().getGeorefMarkers(),
                Collections.emptyMap(), Collections.emptyMap(), "host-test",
                Collections.singletonMap("TESTAPP_GPU_UPLOAD_METHOD", 4d));
        apply.invoke(rules, remote);
        require(rules.getUploadSelection().getMethod() == 4 && notices.get() == 1, "Rules did not publish once");
        for (double invalid : new double[]{-1, 5, .5, Double.NaN, Double.POSITIVE_INFINITY}) {
            long revision = rules.getUploadSelection().getRevision();
            require(!rules.setUploadMethod(invalid, "ui"), "Invalid enum accepted");
            require(rules.getUploadSelection().getRevision() == revision, "Invalid value changed snapshot");
        }
        for (int i = 0; i < 5; i++) {
            require(rules.setUploadMethod(i, "ui"), "Valid selection rejected");
            apply.invoke(rules, remote);
            require(rules.getUploadSelection().getMethod() == i, "Late rules overwrote user's tap");
            require(((Integer) FlyoverRules.class.getMethod("int", String.class, int.class).invoke(rules, "TESTAPP_GPU_UPLOAD_METHOD", -1)) == i
                    && ((Long) FlyoverRules.class.getMethod("long", String.class, long.class).invoke(rules, "TESTAPP_GPU_UPLOAD_METHOD", -1L)) == i
                    && rules.dbl("TESTAPP_GPU_UPLOAD_METHOD", -1) == i, "Lookup ignores session choice");
        }
        rules.removeUploadListener(listener);
        int before = notices.get(); rules.setUploadMethod(0, "ui");
        require(notices.get() == before, "Detached listener still called");
        System.out.println("PASS rulesDefault=0 valid=5 invalid=5 lateResponseProtected=5 listenerDetached=1");
    }
}
