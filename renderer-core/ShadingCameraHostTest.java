package com.iosmaps.renderer.demo;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Collections;
/** Purpose: check real day STYL sampling and actual material35 alongside camera Q/C.
 * Invocation: host JVM with ISL2 and real road DvMt paths. Contract: synthetic camera
 * is explicit, actual generated assets are unaltered. Verification: no Android/UI claim. */
public final class ShadingCameraHostTest {
    public static void main(String[] args) throws Exception {
        IosSceneLighting s=new IosSceneLighting(Files.readAllBytes(Path.of(args[0])));
        if(!s.hasDay)throw new AssertionError("Day asset absent");
        check(s.day(0,18),.9);check(s.day(1,18),0);check(s.day(2,18),204.0/255);
        check(s.day(0,15.5f),.725);check(s.day(2,8),1);
        int[] rgb={63,78,119,155,196,237,212,226,240};
        for(int i=0;i<9;i++)check(s.day(i+3,18),rgb[i]/255.0);
        double c=IosSceneLighting.cameraRange(2400,Math.toRadians(30),4096*8192.0);
        double q=IosSceneLighting.cameraQ(c,Math.toRadians(30),1080,2400,1,512);
        check(q,16);check(c,5348.753913337701);
        System.out.printf("camera 1080x2400 FOV30 unit8192 C=%.9f Mercator-metres Q=%.9f%n",c,q);
        DaVinciMaterial road=DaVinciMaterial.decode(Files.readAllBytes(Path.of(args[1])),18,Collections.emptyMap());
        check(road.ssaoIntensity,0);
        System.out.println("PASS real STYL SSAO/sky; fractional interpolation; real road key35=0");
    }
    private static void check(double a,double b){if(Math.abs(a-b)>1e-5)throw new AssertionError(a+" != "+b);}
}
