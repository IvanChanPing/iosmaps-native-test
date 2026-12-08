package com.iosmaps.renderer.demo;

import java.lang.reflect.Field;
import java.util.*;

/** Purpose: test production viewport/source demand without starting Android or network loaders.
 * Invocation: host java PaintDemandHost. Contract: allocate an unconstructed client solely
 * for its pure setPaintWindow/paintSignature methods; never call fetch, refresh or close.
 * Verification: display14/15/16/17/19, global64 cap, deterministic parent signatures/dateline. */
public final class PaintDemandHost {
    @SuppressWarnings("unchecked")
    public static void main(String[] args) throws Exception {
        Field f=sun.misc.Unsafe.class.getDeclaredField("theUnsafe");f.setAccessible(true);
        NativeTileClient c=(NativeTileClient)((sun.misc.Unsafe)f.get(null)).allocateInstance(NativeTileClient.class);
        Field window=NativeTileClient.class.getDeclaredField("paintWindow");window.setAccessible(true);
        for(int zoom:new int[]{14,15,16,17,19}) {
            double cx=1206.54,cy=1539.2;
            c.setPaintWindow(zoom,cx,cy,cx-3,cy-3,cx+3,cy+3);
            Map<TileKey,List<TileKey>> demand=(Map<TileKey,List<TileKey>>)window.get(c);
            int count=0;
            for(Map.Entry<TileKey,List<TileKey>> e:demand.entrySet()) for(TileKey k:e.getValue()) {
                GroundPaintHost.require(k.z==Math.min(17,zoom),"Source level matches display clamp");
                GroundPaintHost.require(e.getKey().z==14 && e.getKey().x==(k.x>>(k.z-14)) && e.getKey().y==(k.y>>(k.z-14)),"Parent placement");count++;
            }
            GroundPaintHost.require(zoom==14?count==0:count==64,"Global count cap");
            String signature=demand.isEmpty()?"":c.paintSignature(demand.keySet().iterator().next());
            TileKey key=demand.isEmpty()?new TileKey(14,0,0):demand.keySet().iterator().next();
            c.setPaintWindow(zoom,cx,cy,cx-3,cy-3,cx+3,cy+3);
            GroundPaintHost.require(signature.equals(c.paintSignature(key)),"Stable signature");
            System.out.println("DEMAND display="+zoom+" source="+(zoom<15?0:Math.min(17,zoom))+" tiles="+count);
        }
        c.setPaintWindow(17,-.001,0,-.01,-.01,.01,.01);
        Map<TileKey,List<TileKey>> demand=(Map<TileKey,List<TileKey>>)window.get(c);
        for(List<TileKey> list:demand.values())for(TileKey k:list)
            GroundPaintHost.require(k.x>=0&&k.x<(1<<17)&&k.y>=0&&k.y<(1<<17),"Wrapped/bounded coordinates");
        System.out.println("PASS demand cap, source clamp, stable signatures and dateline");
    }
}
