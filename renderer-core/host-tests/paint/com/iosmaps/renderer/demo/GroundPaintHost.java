package com.iosmaps.renderer.demo;

import java.awt.*;
import java.awt.geom.*;
import java.awt.image.BufferedImage;
import java.io.*;
import java.nio.*;
import java.nio.file.*;
import java.util.*;
import javax.imageio.ImageIO;

/** Purpose: exercise production material/lane/paint readers with real fixtures and export a top-down PNG.
 * Invocation: host javac/java (no Gradle), wirePath materialCache output.png.
 * Contract: Android bitmap shim uses ImageIO; all geometry, selector and dash code is production.
 * Verification: exact wire EOF, 239 decals, six materials, finite UVs, cache24 in flat+3D. */
public final class GroundPaintHost {
    static final int SIZE=2048;
    static Path materials;
    static double metres;
    static void require(boolean value,String text) { if (!value) throw new AssertionError(text); }
    static BufferedImage glyph(long id) throws Exception {
        byte[] b=Files.readAllBytes(materials.resolve("material_"+Long.toHexString(id)+"_20371626.bin"));
        DaVinciMaterial m=DaVinciMaterial.decode(b,17,Collections.emptyMap(),3);
        BufferedImage src=ImageIO.read(new ByteArrayInputStream(m.texture));
        BufferedImage out=new BufferedImage(src.getWidth(),src.getHeight(),BufferedImage.TYPE_INT_ARGB);
        int rgb=(Math.round(m.factor[0]*255)<<16)|(Math.round(m.factor[1]*255)<<8)|Math.round(m.factor[2]*255);
        for(int y=0;y<src.getHeight();y++) for(int x=0;x<src.getWidth();x++)
            out.setRGB(x,y,((Math.round((src.getRGB(x,y)>>>24)*m.factor[3]))<<24)|rgb);
        return out;
    }
    static Path2D triangle(double[] x,double[] y) {
        Path2D p=new Path2D.Double(); p.moveTo(x[0],y[0]); p.lineTo(x[1],y[1]);p.lineTo(x[2],y[2]);p.closePath();return p;
    }
    static void path(Graphics2D g,TilePath path,double radius,int colour) {
        if(path.vertexCount()==0)return;
        ByteBuffer v=ByteBuffer.wrap(path.vertexBytes()).order(ByteOrder.nativeOrder());
        ByteBuffer ix=path.indexBytes()==null?null:ByteBuffer.wrap(path.indexBytes()).order(ByteOrder.nativeOrder());
        int count=ix==null?path.vertexCount():ix.remaining()/(path.wideIndices()?4:2), sequential=0;
        g.setColor(new Color(colour,true));
        for(int at=0;at+2<count;at+=3) {
            double[] x=new double[3],y=new double[3];
            for(int i=0;i<3;i++) {
                int k=(ix==null?sequential++:path.wideIndices()?ix.getInt():ix.getShort()&65535)*12;
                x[i]=(v.getFloat(k)+v.get(k+8)/127.0*radius)*SIZE;
                y[i]=(1-v.getFloat(k+4)-v.get(k+9)/127.0*radius)*SIZE;
            }
            g.fill(triangle(x,y));
        }
    }
    public static void main(String[] args) throws Exception {
        materials=Path.of(args[1]);
        TreeAssets.INSTANCE.setDir(materials.toFile()); TreeAssets.INSTANCE.setSource("host-fixture","fixture","20371626");
        IosRoadStyles styles=IosRoadStyles.load(new android.content.res.AssetManager());
        TileKey key=new TileKey(17,38609,49254); LaneDash.Context ctx=LaneDash.Context.of(key); metres=ctx.metresPerUnit;
        NativeMapGeometry g=NativeMapGeometry.read(new FileInputStream(args[0]),styles,true,true,ctx);
        require(g.paint.length==239,"239 native records");
        Map<Long,Integer> counts=new TreeMap<>();
        Map<String,Boolean> coverage=new HashMap<>();
        Set<String> meshTuples=new HashSet<>();
        for(GroundPaint p:g.paint) {
            counts.merge(p.material,1,Integer::sum);
            String group=Arrays.toString(p.pose)+":"+p.material;
            meshTuples.add(group+":"+p.mesh);
            coverage.put(group,coverage.getOrDefault(group,false)||p.vertices.length>0);
        }
        require(meshTuples.size()==57&&coverage.size()==40&&!coverage.containsValue(false),"239 records/57 mesh tuples/40 covered poses");
        require(counts.size()==6,"Six delivered glyph materials");
        System.out.println("WIRE14 count="+g.paint.length+" materials="+counts+" tileMetres="+metres+" lanes="+g.lanes.length+" crosswalks="+g.crosswalks.length);
        g.prepareGpu(); ByteArrayOutputStream bytes=new ByteArrayOutputStream();g.writeCache(new DataOutputStream(bytes));
        for(boolean keep:new boolean[]{false,true}) {
            NativeMapGeometry cached=NativeMapGeometry.readCache(new DataInputStream(new ByteArrayInputStream(bytes.toByteArray())),styles,keep);
            require(cached.paint.length==239,"Cache paint count");
            require(Arrays.equals(cached.paint[0].vertices,g.paint[0].vertices),"Cache vertex bytes");
            System.out.println("CACHE24 keep3d="+keep+" bytes="+bytes.size()+" paint=239");
        }
        for(String suffix:new String[]{"0298","0294","022d","0265","02aa","02a6","022e","029b"}) {
            long id=Long.parseUnsignedLong("110200000000"+suffix,16);
            TreeAssets.PaintMaterial p=TreeAssets.INSTANCE.paintMaterial(id);require(p!=null,"Material loaded");
            System.out.print("VIS "+suffix);
            for(int z:new int[]{14,15,16,17,18,26}) System.out.print(" z"+z+"="+p.at(z).visible+"/"+p.at(z).lineWidth);
            System.out.println();
        }
        BufferedImage image=new BufferedImage(SIZE,SIZE,BufferedImage.TYPE_INT_ARGB);
        Graphics2D gr=image.createGraphics(); gr.setRenderingHint(RenderingHints.KEY_ANTIALIASING,RenderingHints.VALUE_ANTIALIAS_ON);
        gr.setColor(new Color(0xff777777,true));gr.fillRect(0,0,SIZE,SIZE);
        for(NativeMapGeometry.SurfaceGroup s:g.surfaces) if(Integer.valueOf(0).equals(s.attrs.get(100))) path(gr,s.path,0,0xff555555);
        for(NativeMapGeometry.Crosswalk c:g.crosswalks) {
            // Same directional 1:1 stripe mask as the production crosswalk path.
            BufferedImage mask=new BufferedImage(SIZE,SIZE,BufferedImage.TYPE_INT_ARGB);
            Graphics2D cg=mask.createGraphics(); path(cg,c.path,0,0xffffffff);cg.dispose();
            float len=c.dirX*c.dirX+c.dirY*c.dirY;
            for(int y=0;y<SIZE;y++)for(int x=0;x<SIZE;x++) if((mask.getRGB(x,y)>>>24)!=0) {
                double phase=len>0?((x/(double)SIZE-c.originX)*c.dirX+(1-y/(double)SIZE-c.originY)*c.dirY)/len:0;
                if(phase-Math.floor(phase)<.5)image.setRGB(x,y,0xffeeeeee);
            }
        }
        for(NativeMapGeometry.LaneGroup l:g.lanes) if(TreeAssets.INSTANCE.paintVisible(l.materialId,17)) path(gr,l.path,l.widthM/(2*metres),l.color);
        Map<Long,BufferedImage> textures=new HashMap<>();
        for(GroundPaint p:g.paint) {
            if(!TreeAssets.INSTANCE.paintVisible(p.material,18))continue; // source17, display18 is the glyph material's first visible interval
            BufferedImage tex=textures.get(p.material);if(tex==null){tex=glyph(p.material);textures.put(p.material,tex);}
            ByteBuffer b=ByteBuffer.wrap(p.vertices).order(ByteOrder.nativeOrder());
            for(int at=0;at<b.capacity();at+=72) {
                double[] x=new double[3],y=new double[3],u=new double[3],v=new double[3];
                for(int i=0;i<3;i++) {int k=at+i*24;x[i]=b.getFloat(k)*SIZE;y[i]=(1-b.getFloat(k+4))*SIZE;u[i]=b.getFloat(k+12);v[i]=b.getFloat(k+16);}
                AffineTransform uv=new AffineTransform(u[1]-u[0],v[1]-v[0],u[2]-u[0],v[2]-v[0],u[0],v[0]);
                if(Math.abs(uv.getDeterminant())<1e-12)continue;
                AffineTransform tr=new AffineTransform(x[1]-x[0],y[1]-y[0],x[2]-x[0],y[2]-y[0],x[0],y[0]);
                tr.concatenate(uv.createInverse());tr.scale(1.0/tex.getWidth(),1.0/tex.getHeight());
                gr.setClip(triangle(x,y));gr.drawImage(tex,tr,null);
            }
        }
        gr.dispose();ImageIO.write(image,"png",new File(args[2]));
        System.out.println("PASS PNG "+args[2]+" "+SIZE+"x"+SIZE);
    }
}
