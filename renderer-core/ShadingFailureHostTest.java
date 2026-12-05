package com.iosmaps.renderer.demo;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.robolectric.RobolectricTestRunner;
import org.robolectric.annotation.Config;
import org.robolectric.annotation.GraphicsMode;

/** Purpose: exercise real rules rejection and captured material cache ownership.
 * Invocation: host Robolectric with production Kotlin/Java, original PNG/DvMt files.
 * Contract: no network or invented material records; callbacks synchronize workers.
 * Verification: JVM/Android bitmap slice, not application UI or phone rendering. */
@RunWith(RobolectricTestRunner.class)
@Config(manifest = Config.NONE, sdk = 35)
@GraphicsMode(GraphicsMode.Mode.NATIVE)
public class ShadingFailureHostTest {
    @Test public void invalidSnapshotRetainsRules() throws Exception {
        var rules=com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        String text=Files.readString(Path.of("renderer-core/flyover-rules.json"));
        rules.parse(text,"actual repository");
        var before=rules.getCurrent();
        String[] keys={"TESTAPP_SSAO_SCALE","TESTAPP_SSAO_BLUR_SIZE","TESTAPP_SHADOW_FADE_SPAN","TESTAPP_RIBBON_UNITS_PER_METRE"};
        double[] invalid={0,33,0,0};
        for(int i=0;i<keys.length;i++) {
            var json=new org.json.JSONObject(text);json.getJSONObject("tune").put(keys[i],invalid[i]);
            boolean rejected=false;
            try{rules.parse(json.toString(),"invalid host snapshot");}catch(IllegalArgumentException expected){rejected=true;}
            if(!rejected || rules.getCurrent()!=before)throw new AssertionError("Invalid snapshot published: "+keys[i]);
        }
        System.out.println("PASS invalid live snapshots rejected; prior Rules retained (GPU continuation tested separately)");
    }
    @Test public void actualImagesShareAcrossBindingsAndRows() throws Exception {
        var assets=TreeAssets.INSTANCE;
        Path folder=Path.of(".shading-host/batch6/material-cache");Files.createDirectories(folder);
        Files.copy(Path.of(".shading-host/batch2/materials/11020000000000fd.bin"),folder.resolve("material_11020000000000fd_20323055.bin"),java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        assets.setDir(folder.toFile());assets.setSource("host-disk-only",null,"20323055");
        var a=assets.bindMaterial(0x11020000000000fdL,Map.of(5,19,100,11),false);
        var b=assets.bindMaterial(0x11020000000000fdL,Map.of(5,19,100,11,999,1),false);
        CountDownLatch ready=new CountDownLatch(2);assets.setRenderAgain(ready::countDown);
        if(assets.material(a,16)!=null || assets.material(b,17)!=null)throw new AssertionError("Unexpected warm binding");
        if(!ready.await(20,TimeUnit.SECONDS))throw new AssertionError("Worker did not publish captured materials");
        var low=assets.material(a,16);var high=assets.material(a,17);var other=assets.material(b,17);
        if(low==null || high==null || other==null || low.pixels!=high.pixels || high.pixels!=other.pixels
                || low.imageId!=other.imageId || low.factor[3]==high.factor[3])throw new AssertionError("Image/uniform identity conflated");
        assets.releaseMaterial(a);assets.releaseMaterial(b);assets.setRenderAgain(null);
        System.out.println("PASS actual PNG shared across feature bindings and zoom rows; factors remain distinct; pins released");
    }
    @Test public void actualWireCacheAndMap() throws Exception {
        DetailedLaneHostTest.main(new String[]{"renderer-core/android-demo/app/src/main/assets",
                ".shading-host/batch6/current.nxyp",".shading-host/batch6"});
    }
}
