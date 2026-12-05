package com.iosmaps.renderer.demo;
import java.io.*;
import java.nio.file.*;
import java.util.*;
import javax.imageio.ImageIO;
/** Purpose: resolve actual lane selectors/ranges and export original PNG pixels.
 * Invocation: host JVM, captured-material directory and output directory.
 * Contract: production parser/metric, actual sheets only. Verification: key10 at16/17. */
public final class RibbonMaterialHostTest {
    public static void main(String[] args) throws Exception {
        String[] ids={"1102000000000294","1102000000000298","110200000000025e"};
        float[] widths={.3f,.1f,.13f}, below={.6f,.2f,.1f};
        int[] widthsPx={18,6,14}, heightsPx={60,180,196};
        double latitude=Math.atan(Math.sinh(Math.PI*(1-2*49264.5/131072)));
        float units=(float)(1/IosSceneLighting.metresPerPixel(latitude,131072));
        for(int i=0;i<ids.length;i++) {
            byte[] data=Files.readAllBytes(Path.of(args[0],ids[i]+".bin"));
            DaVinciMaterial m=DaVinciMaterial.decode(data,17,Collections.emptyMap(),3);
            if(m.lineWidth==null || m.lineWidth!=widths[i])throw new AssertionError("z17 width "+ids[i]);
            DaVinciMaterial low=DaVinciMaterial.decode(data,16,Collections.emptyMap(),3);
            if(low.lineWidth==null || low.lineWidth!=below[i])throw new AssertionError("z16 width "+ids[i]);
            if(DaVinciMaterial.decode(data,16.999f,Collections.emptyMap(),3).lineWidth!=below[i])
                throw new AssertionError("Half-open width range");
            var image=ImageIO.read(new ByteArrayInputStream(m.texture));
            int w=image.getWidth(),h=image.getHeight();
            if(w!=widthsPx[i] || h!=heightsPx[i])throw new AssertionError("Native dimensions");
            try(var out=new DataOutputStream(Files.newOutputStream(Path.of(args[1],ids[i]+".native")))) {
                out.writeInt(w);out.writeInt(h);for(float f:m.factor)out.writeFloat(f);
                out.writeFloat(m.lineWidth);out.writeFloat(units);
                for(int y=0;y<h;y++)for(int x=0;x<w;x++) {
                    int c=image.getRGB(x,y);out.writeByte(c>>16);out.writeByte(c>>8);out.writeByte(c);out.writeByte(c>>>24);
                }
            }
            System.out.printf(Locale.ROOT,"material=%s z17 width=%.9fm repeat=%.9fm image=%dx%d z16width=%.9fm unitsPerMetre=%.9f%n",
                    ids[i],m.lineWidth,m.lineWidth*h/w,w,h,low.lineWidth,units);
        }
        var crosswalk=DaVinciMaterial.decode(Files.readAllBytes(Path.of(args[0],"11020000000000fd.bin")),17,Collections.emptyMap());
        if(crosswalk.lineWidth!=null)throw new AssertionError("Absent width lost");
        System.out.println("PASS 3 materials, selected half-open key10 ranges, absent-width0.2 contract; actual PNG exports");
    }
}
