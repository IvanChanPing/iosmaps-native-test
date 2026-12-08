package android.graphics;
// Purpose: host-only ImageIO adapter for production paint PNG decoding. Invocation:
// host paint verifier only, never Android packaging. Contract: unpremultiplied ARGB.
public final class Bitmap {
    final java.awt.image.BufferedImage image;
    Bitmap(java.awt.image.BufferedImage image) { this.image=image; }
    public int getWidth(){return image.getWidth();}
    public int getHeight(){return image.getHeight();}
    public void getPixels(int[] p,int offset,int stride,int x,int y,int w,int h){image.getRGB(x,y,w,h,p,offset,stride);}
    public void recycle(){}
}
