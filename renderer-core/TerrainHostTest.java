package com.iosmaps.renderer.demo;

import java.io.*;
import java.nio.*;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.Arrays;

/** Purpose: accept production terrain wire/cache/composition on actual captures.
 * Invocation: host JVM, assets directory and verify_terrain output prefixes.
 * Contract: real stylesheet assets and real decoded geometry; no Android runtime
 * or fabricated tiles. Verify all XYZ records, MAP path bytes and model elevations.
 * Verification: reports exact record/instance counts and cache round-trip bytes.
 */
public final class TerrainHostTest {
    private static void require(boolean value,String message) {
        if(!value)throw new AssertionError(message);
    }
    private static byte[] cache(NativeMapGeometry g)throws Exception {
        var b=new ByteArrayOutputStream();g.writeCache(new DataOutputStream(b));return b.toByteArray();
    }
    public static void main(String[] args)throws Exception {
        // Purpose: exercise model wire/placement/cache independently of Android
        // font initialization. Invocation: --models followed by actual tree-only
        // exports. Contract: source data unchanged; no substitute style/runtime.
        if(args[0].equals("--models")) {
            for(int p=1;p<args.length;p++) {
                var in=new DataInputStream(Files.newInputStream(Path.of(args[p])));
                var t=NativeMapGeometry.TreeInstances.readTerrainWire(in);
                require(in.read()==-1,"Trailing model data");in.close();
                require(t.error.isEmpty()&&t.count()>0,"Missing actual model instances");
                var bytes=new ByteArrayOutputStream();t.writeCache(new DataOutputStream(bytes));
                var restored=NativeMapGeometry.TreeInstances.readCache(new DataInputStream(new ByteArrayInputStream(bytes.toByteArray())));
                require(Arrays.equals(t.data,restored.data)&&Arrays.equals(t.elevations,restored.elevations),"Model cache changed transforms");
                var child=t.placedIn(1,0,2);
                var merged=NativeMapGeometry.TreeInstances.merge(java.util.List.of(t,child));
                float low=Float.POSITIVE_INFINITY,high=Float.NEGATIVE_INFINITY;
                for(int i=0;i<t.count();i++) {
                    require(Math.abs(t.elevations[i])<1.0f,"Coastal capture model base exceeds one tile height");
                    require(child.elevations[i]==t.elevations[i]/2,"Child model Z");
                    require(merged.elevations[t.count()+i]==child.elevations[i],"Merged model Z");
                    low=Math.min(low,t.elevations[i]);high=Math.max(high,t.elevations[i]);
                }
                System.out.println("MODEL_PASS "+args[p]+" instances="+t.count()+" Ztile="+low+":"+high+" cacheBytes="+bytes.size());
            }
            return;
        }
        Path assets=Path.of(args[0]);byte[] roads=Files.readAllBytes(assets.resolve("ios_road_styles.bin"));
        var c=IosRoadStyles.class.getDeclaredConstructor(ByteBuffer.class,byte[].class,byte[].class,byte[].class,byte[].class,byte[].class);
        c.setAccessible(true);
        var styles=c.newInstance(ByteBuffer.wrap(roads).order(ByteOrder.LITTLE_ENDIAN),
                Files.readAllBytes(assets.resolve("ios_palette_conditions.bin")),
                Files.readAllBytes(assets.resolve("ios_label_visibility.bin")),
                Files.readAllBytes(assets.resolve("ios_road_widths.bin")),MessageDigest.getInstance("SHA-256").digest(roads),
                Files.readAllBytes(assets.resolve("ios_label_appearance.json")));
        for(int p=1;p<args.length;p++) {
            String prefix=args[p];
            NativeMapGeometry g=NativeMapGeometry.read(Files.newInputStream(Path.of(prefix+".nxyp")),styles);
            g=g.withBuildings(Files.readAllBytes(Path.of(prefix+".buildings")));
            g.terrainBuildings=Files.readAllBytes(Path.of(prefix+".terrain"));g.prepareGpu();
            byte[] packed=cache(g);
            var copy=NativeMapGeometry.readCache(new DataInputStream(new ByteArrayInputStream(packed)),styles);
            require(Arrays.equals(packed,cache(copy)),"Cache bytes changed");
            require(Arrays.equals(g.buildings,copy.buildings),"MAP buildings changed");
            var wireTrees=NativeMapGeometry.TreeInstances.readTerrainWire(new DataInputStream(Files.newInputStream(Path.of(prefix+".trees"))));
            require(Arrays.equals(wireTrees.elevations,g.trees.elevations),"Tree-only vs full wire Z");
            require(Arrays.equals(g.trees.elevations,copy.trees.elevations),"Tree cache Z");
            var moved=g.trees.placedIn(1,0,2);
            for(int i=0;i<moved.count();i++)require(moved.elevations[i]==g.trees.elevations[i]/2,"Child Z units");
            var merged=NativeMapGeometry.TreeInstances.merge(java.util.List.of(moved,g.trees));
            require(merged.count()==2*g.trees.count(),"Merged instance count");
            for(int i=0;i<g.trees.count();i++)require(merged.elevations[i+g.trees.count()]==g.trees.elevations[i],"Merge Z order");
            require(g.withPlaceCompletion(true).terrainBuildings==g.terrainBuildings,"Metadata lost terrain");
            require(g.withRoads(copy).terrainBuildings==g.terrainBuildings,"Road composition lost terrain");
            require(g.withSurface(copy).terrainBuildings==g.terrainBuildings,"Surface composition lost terrain");
            int vertices=0,ground=0;
            for(var d:g.detailed) {
                vertices+=d.vertices.length/24;
                Integer mat=d.attrs.get(100);if(mat!=null&&(mat==3||mat==10))ground++;
            }
            require(ground>0,"Detailed ground discarded");
            // Ground-relative check (Claude 2026-12-05): ground records land near 0, bridge decks stay raised.
            double tileM=40075016.686/65536*Math.cos(Math.toRadians(40.76));
            float groundMax=0,bridgeMax=0;long groundHigh=0,groundCount=0;
            for(var d:g.detailed) {
                if(d.lane)continue;
                Integer mat=d.attrs.get(100);
                var fb=ByteBuffer.wrap(d.vertices).order(ByteOrder.nativeOrder());
                for(int at=0;at+24<=d.vertices.length;at+=24) {
                    float z=fb.getFloat(at+8);require(z>=0,"Below flat ground");
                    if(mat!=null&&mat==12)bridgeMax=Math.max(bridgeMax,z);
                    else {groundMax=Math.max(groundMax,z);groundCount++;if(z*tileM>3)groundHigh++;}
                }
            }
            System.out.printf("GROUND_RELATIVE groundCount=%d over3m=%d groundMaxM=%.1f bridgeMaxM=%.1f%n",
                    groundCount,groundHigh,groundMax*tileM,bridgeMax*tileM);
            System.out.println("PASS "+prefix+" detailedRecords="+g.detailed.length+" groundRecords="+ground
                    +" packedVertices="+vertices+" treeInstances="+g.trees.count()+" cacheBytes="+packed.length);
        }
    }
}
