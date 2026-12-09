import com.github.javaparser.StaticJavaParser;
import com.github.javaparser.ParserConfiguration;
import java.nio.file.Files;
import java.nio.file.Path;

/** Purpose: run the production paint-preparation loop against real NXYP/DvMt fixtures.
 * Invocation: host source launcher + JavaParser; args: renderer source, generated source, baseline|candidate.
 * Contract: AST extraction preserves the method; base paths are resident and the JNI sink counts uploads.
 * Existing host classes decode real fixtures. This tests scheduling, not Android integration or GPU pixels.
 * Verification: generated probe takes wire/material paths and checks budget, zoom transitions and reuse. */
class PaintReadinessRegression {
    public static void main(String[] args) throws Exception {
        StaticJavaParser.getParserConfiguration().setLanguageLevel(ParserConfiguration.LanguageLevel.JAVA_17);
        boolean baseline=args[2].equals("baseline");
        var renderer=StaticJavaParser.parse(Path.of(args[0])).getClassByName("NativeGpuRenderer").orElseThrow();
        String method=renderer.getMethodsByName(baseline?"uploadSome":"uploadPaint").get(0).toString();
        String call=baseline?"uploadSome(item,g)":"uploadPaint(item,g,zoom)";
        String source="""
            package com.iosmaps.renderer.demo;
            import java.io.*;
            public class PaintReadinessProbe {
                static final class Cached { long[] paintIds; long bytes; }
                long owner,gpuBytes,uploadedThisFrame,uploadNanosFrame,calls;
                int uploadPiecesFrame;
                static final long UPLOAD_TIME_BUDGET_NS=4_000_000L;
                boolean upload(Cached item,TilePath path) { return true; }
                long addPaint(long owner,byte[] vertices,byte[] rgba,int w,int h) { return ++calls; }
                void frame() { uploadNanosFrame=0; uploadPiecesFrame=0; }
                boolean run(Cached item,NativeMapGeometry g,float zoom) { return __CALL__; }
                __METHOD__
                static void require(boolean ok,String message) { if(!ok) throw new AssertionError(message); }
                public static void main(String[] args) throws Exception {
                    TreeAssets.INSTANCE.setDir(new File(args[1]));
                    TreeAssets.INSTANCE.setSource("host-fixture","fixture","20371626");
                    IosRoadStyles styles=IosRoadStyles.load(new android.content.res.AssetManager());
                    NativeMapGeometry g=NativeMapGeometry.read(new FileInputStream(args[0]),styles,true,true,
                        LaneDash.Context.of(new TileKey(17,38609,49254)));
                    require(g.paint.length==239,"Expected 239 real records");
                    int expected=0;
                    for(GroundPaint p:g.paint) {
                        var m=TreeAssets.INSTANCE.paintMaterial(p.material);
                        require(m!=null&&m.rgba!=null,"Material missing");
                        require(!m.at(17).visible&&m.at(18).visible,"Real material zoom boundary");
                        if(p.vertices.length>0) expected++;
                    }
                    var probe=new PaintReadinessProbe(); var item=new Cached();
                    probe.uploadPiecesFrame=1; probe.uploadNanosFrame=UPLOAD_TIME_BUDGET_NS;
                    boolean ready=probe.run(item,g,17);
                    if(__BASELINE__) {
                        require(!ready,"Baseline must expose hidden-paint readiness failure");
                        System.out.println("BASELINE REPRODUCED: hidden paint blocks readiness"); return;
                    }
                    require(ready&&probe.calls==0,"Hidden paint must not upload or block");
                    require(!probe.run(item,g,18)&&probe.calls==0,"Visible paint must honor consumed budget");
                    ready=false;
                    for(int n=0;n<=expected&&!ready;n++) { probe.frame(); ready=probe.run(item,g,18); }
                    require(ready&&probe.calls==expected,"Visible records upload once");
                    probe.uploadPiecesFrame=1; probe.uploadNanosFrame=UPLOAD_TIME_BUDGET_NS;
                    require(probe.run(item,g,17)&&probe.run(item,g,18)&&probe.calls==expected,"Revisit reuses IDs");
                    var pending=new Cached();
                    require(!probe.run(pending,g,18),"Fresh visible tile waits for budget");
                    require(probe.run(pending,g,17),"Zoom-out stops hidden-paint wait");
                    System.out.println("CANDIDATE PASS: records=239 uploads="+expected+" budget/zoom/revisit");
                }
            }
            """.replace("__CALL__",call).replace("__METHOD__",method).replace("__BASELINE__",Boolean.toString(baseline));
        Path output=Path.of(args[1]); Files.createDirectories(output.getParent()); Files.writeString(output,source);
        StaticJavaParser.parse(output); System.out.println("Generated and parsed "+output);
    }
}
