package com.iosmaps.renderer.demo;
import java.io.*;
import java.nio.*;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.*;
/** Purpose: test grouped ribbon wire/cache using actual NXYP and style assets.
 * Invocation: host JVM, assets directory, actual NXYP, export directory.
 * Contract: original source only; round-trip every group byte and count all77 strips.
 * Verification: native test consumes these exact Java-produced source buffers. */
public final class DetailedLaneHostTest {
    public static void main(String[] args) throws Exception {
        Path assets=Path.of(args[0]);byte[] roads=Files.readAllBytes(assets.resolve("ios_road_styles.bin"));
        var c=IosRoadStyles.class.getDeclaredConstructor(ByteBuffer.class,byte[].class,byte[].class,byte[].class,byte[].class,byte[].class);
        c.setAccessible(true);
        var styles=c.newInstance(ByteBuffer.wrap(roads).order(ByteOrder.LITTLE_ENDIAN),
                Files.readAllBytes(assets.resolve("ios_palette_conditions.bin")),Files.readAllBytes(assets.resolve("ios_label_visibility.bin")),
                Files.readAllBytes(assets.resolve("ios_road_widths.bin")),MessageDigest.getInstance("SHA-256").digest(roads),
                Files.readAllBytes(assets.resolve("ios_label_appearance.json")));
        var g=NativeMapGeometry.read(Files.newInputStream(Path.of(args[1])),styles);g.prepareGpu();
        var bytes=new ByteArrayOutputStream();g.writeCache(new DataOutputStream(bytes));
        var copy=NativeMapGeometry.readCache(new DataInputStream(new ByteArrayInputStream(bytes.toByteArray())),styles);
        var again=new ByteArrayOutputStream();copy.writeCache(new DataOutputStream(again));
        if(!Arrays.equals(bytes.toByteArray(),again.toByteArray()))throw new AssertionError("Cache bytes changed");
        int groups=0,strips=0,points=0;
        for(int i=0;i<g.detailed.length;i++) {
            DetailedSurface d=g.detailed[i], restored=copy.detailed[i];
            if(!Arrays.equals(d.vertices,restored.vertices) || !Arrays.equals(d.uv,restored.uv))throw new AssertionError("Group cache changed");
            if(!d.lane)continue;groups++;
            ByteBuffer in=ByteBuffer.wrap(d.vertices).order(ByteOrder.nativeOrder());int vertices=0;
            while(in.hasRemaining()){int n=in.getInt();strips++;points+=n;vertices+=6*(n-1);in.position(in.position()+n*12);}
            if(vertices!=d.vertexCount)throw new AssertionError("GPU byte accounting");
            Files.write(Path.of(args[2],Long.toHexString(d.materialId)+".ribbon"),d.vertices);
        }
        if(groups!=5 || strips!=77 || points!=383)throw new AssertionError("Full source census");
        System.out.println("PASS groups="+groups+" strips="+strips+" points="+points+" cacheBytes="+bytes.size()+" cacheFormat="+NativeMapGeometry.CACHE_FORMAT);
    }
}
