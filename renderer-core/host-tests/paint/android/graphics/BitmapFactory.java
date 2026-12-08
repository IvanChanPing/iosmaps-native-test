package android.graphics;
// Purpose: host-only bitmap decoder using installed Java ImageIO; no Android runtime
// claim. Invocation: production TreeAssets in the host road-paint test.
public final class BitmapFactory {
    public static Bitmap decodeByteArray(byte[] bytes,int offset,int count) {
        try {java.awt.image.BufferedImage i=javax.imageio.ImageIO.read(new java.io.ByteArrayInputStream(bytes,offset,count));return i==null?null:new Bitmap(i);}
        catch(java.io.IOException e){return null;}
    }
}
