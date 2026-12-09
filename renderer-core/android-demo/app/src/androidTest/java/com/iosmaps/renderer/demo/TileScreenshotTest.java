package com.iosmaps.renderer.demo;

import android.content.Context;
import android.content.Intent;
import android.graphics.Bitmap;
import androidx.test.core.app.ActivityScenario;
import androidx.test.ext.junit.runners.AndroidJUnit4;
import androidx.test.platform.app.InstrumentationRegistry;
import androidx.test.runner.screenshot.Screenshot;
import org.junit.Test;
import org.junit.runner.RunWith;

/**
 * TileScreenshotTest (Claude 2026-12-09, user: "Firebase Test Lab on a real Pixel").
 * What: opens MapActivity at one exact spot (default Flatiron, 40.739974,-73.991547, Apple zoom 17 — the tile compared
 * against the iOS Simulator capture) and takes screenshots at 30, 60 and 90 s.
 * How it runs: only on Firebase Test Lab via .github/workflows/firebase-tile-compare.yml (gcloud firebase test android run
 * --type instrumentation). Spot can be overridden with instrumentation args camLat / camLng / camZoom.
 * Screenshots: Screenshot.capture().process() -> FirebaseScreenCaptureProcessor (registered in src/androidTest
 * AndroidManifest.xml) -> Test Lab results. The app's own DiagLog lines land in the Test Lab logcat.
 * Status: compile-checked in CI only until the first Test Lab run; real-device rendering UNVERIFIED.
 */
@RunWith(AndroidJUnit4.class)
public class TileScreenshotTest {
    private static float arg(String key, float fallback) {
        String v = InstrumentationRegistry.getArguments().getString(key);
        return v == null ? fallback : Float.parseFloat(v);
    }

    @Test
    public void tileAtSpot() throws Exception {
        Context ctx = InstrumentationRegistry.getInstrumentation().getTargetContext();
        Intent intent = new Intent(ctx, MapActivity.class)
                .putExtra("camLat", arg("camLat", 40.739974f))
                .putExtra("camLng", arg("camLng", -73.991547f))
                .putExtra("camZoom", arg("camZoom", 17f))
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try (ActivityScenario<MapActivity> scenario = ActivityScenario.launch(intent)) {
            for (int s : new int[] {30, 60, 90}) {
                Thread.sleep(30_000L);   // tiles stream in from Apple over the device's network
                Screenshot.capture().setName("tile-" + s + "s").setFormat(Bitmap.CompressFormat.PNG).process();
            }
        }
    }
}
