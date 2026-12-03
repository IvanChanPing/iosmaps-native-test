import java.lang.reflect.*;

/** Host check for RoadLabelPath (iOS findLineLayoutDirection + placeGlyphsOnRoadPath bend rule).
 * Run: javac -d out RoadLabelPathHostTest.java android-demo/app/src/main/java/com/iosmaps/renderer/demo/RoadLabelPath.java
 *      java -cp out RoadLabelPathHostTest */
public class RoadLabelPathHostTest {
    static Object path; static Method layout; static Field gx, gy, tx, ty, dirX, dirY;
    static int fails;
    static void check(String name, boolean ok) { System.out.println((ok ? "PASS " : "FAIL ") + name); if (!ok) fails++; }
    static int run(float[] xs, float[] ys, float anchor, float[] cuts, boolean rev, float bs, float bl) throws Exception {
        return (int) layout.invoke(path, xs, ys, xs.length, anchor, cuts, cuts.length - 1, 1f, rev, bs, bl);
    }
    static float f(Field fl, int i) throws Exception { return ((float[]) fl.get(path))[i]; }
    static float[] even(int n, float w) { float[] c = new float[n + 1]; for (int i = 0; i <= n; i++) c[i] = i * w; return c; }
    public static void main(String[] a) throws Exception {
        Class<?> c = Class.forName("com.iosmaps.renderer.demo.RoadLabelPath");
        Constructor<?> k = c.getDeclaredConstructor(); k.setAccessible(true); path = k.newInstance();
        layout = c.getDeclaredMethod("layout", float[].class, float[].class, int.class, float.class, float[].class,
                int.class, float.class, boolean.class, float.class, float.class); layout.setAccessible(true);
        gx = c.getDeclaredField("gx"); gy = c.getDeclaredField("gy"); tx = c.getDeclaredField("tx"); ty = c.getDeclaredField("ty");
        dirX = c.getDeclaredField("dirX"); dirY = c.getDeclaredField("dirY");
        for (Field x : new Field[]{gx, gy, tx, ty, dirX, dirY}) x.setAccessible(true);
        float[] sx = {0, 200}, sy = {100, 100};
        check("straight fits", run(sx, sy, 100, even(5, 10), false, .8f, .6f) == 0);
        check("straight letter centres 80..120", Math.abs(f(gx, 0) - 80) < 1e-3 && Math.abs(f(gx, 4) - 120) < 1e-3);
        check("straight direction (1,0)", Math.abs(dirX.getFloat(path) - 1) < 1e-6 && Math.abs(dirY.getFloat(path)) < 1e-6);
        check("word longer than road -> OFF_PATH(9)", run(sx, sy, 100, even(5, 50), false, .8f, .6f) == 9);
        check("anchor near end -> OFF_PATH(9)", run(sx, sy, 190, even(5, 10), false, .8f, .6f) == 9);
        float[] rx = {0, 100, 100}, ry = {0, 0, 100}; // 90 degree corner at arc 100
        check("90deg corner, 5 letters -> BENT(0x12)", run(rx, ry, 100, even(5, 10), false, .8f, .6f) == 0x12);
        check("90deg corner, bend disabled -> OK", run(rx, ry, 100, even(5, 10), false, 0f, 0f) == 0);
        float h = (float) (100 / Math.sqrt(2));
        float[] qx = {0, 100, 100 + h}, qy = {0, 0, h}; // 45 degree corner, dot 0.7071
        check("45deg corner, 5 letters (limit .6) -> OK", run(qx, qy, 100, even(5, 10), false, .8f, .6f) == 0);
        check("45deg corner, 3 letters (limit .8) -> BENT", run(qx, qy, 100, even(3, 10), false, .8f, .6f) == 0x12);
        check("45deg corner, 4 letters uses .6 -> OK", run(qx, qy, 100, even(4, 10), false, .8f, .6f) == 0);
        // Direction = normalize(t(start)+t(mid)+t(end)+3*unit(chord)) for the 45deg case, 5 letters of 10.
        run(qx, qy, 100, even(5, 10), false, .8f, .6f);
        double ux = Math.sqrt(.5), sxp = 75, syp = 0, exp = 100 + 25 * ux, eyp = 25 * ux;
        double chx = exp - sxp, chy = eyp - syp, cl = Math.hypot(chx, chy);
        double vx = 1 + 1 + ux + 3 * chx / cl, vy = 0 + 0 + ux + 3 * chy / cl, vl = Math.hypot(vx, vy);
        // mid sample sits exactly at the corner vertex: segment() takes the following segment there.
        double vx2 = 1 + ux + ux + 3 * chx / cl, vy2 = ux + ux + 3 * chy / cl, vl2 = Math.hypot(vx2, vy2);
        float dx = dirX.getFloat(path), dy = dirY.getFloat(path);
        check("direction = iOS 3-tangent + 3*chord formula", (Math.abs(dx - vx / vl) < 1e-4 && Math.abs(dy - vy / vl) < 1e-4)
                || (Math.abs(dx - vx2 / vl2) < 1e-4 && Math.abs(dy - vy2 / vl2) < 1e-4));
        run(sx, sy, 100, even(5, 10), true, .8f, .6f);
        check("reverse: first letter at far end, tangent -x", Math.abs(f(gx, 0) - 120) < 1e-3 && f(tx, 0) < -0.999f);
        float[] zx = {0, 0, 100}, zy = {0, 0, 0}; // duplicate first vertex (zero-length segment)
        check("zero-length segment tolerated", run(zx, zy, 50, even(3, 10), false, .8f, .6f) == 0 && !Float.isNaN(f(gx, 0)));
        System.out.println(fails == 0 ? "ALL PASS" : fails + " FAILED");
        System.exit(fails == 0 ? 0 : 1);
    }
}
