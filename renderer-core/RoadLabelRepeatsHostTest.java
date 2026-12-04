import java.lang.reflect.*;

/** Host check for RoadLabelRepeats (iOS LineLabelPlacer::doUpdatePositions repeat spacing).
 * Run: javac -d out RoadLabelRepeatsHostTest.java android-demo/app/src/main/java/com/iosmaps/renderer/demo/RoadLabelRepeats.java
 *      java -cp out RoadLabelRepeatsHostTest */
public class RoadLabelRepeatsHostTest {
    static int fails;
    static void check(String n, boolean ok) { System.out.println((ok ? "PASS " : "FAIL ") + n); if (!ok) fails++; }
    static String run(Method f, float len, float unit) throws Exception {
        float[] out = new float[64]; int n = (int) f.invoke(null, len, unit, out);
        StringBuilder b = new StringBuilder(); for (int i = 0; i < n; i++) b.append(i == 0 ? "" : ",").append(out[i]); return b.toString();
    }
    public static void main(String[] a) throws Exception {
        Class<?> c = Class.forName("com.iosmaps.renderer.demo.RoadLabelRepeats");
        Method f = c.getDeclaredMethod("fractions", float.class, float.class, float[].class);
        Method p = c.getDeclaredMethod("pointAt", float[].class, float.class, float[].class);
        f.setAccessible(true); p.setAccessible(true);
        // Expected values follow the decompiled rule: n = len/unit, k = highest power of two <= n.
        check("shorter than one unit -> middle only", run(f, 100, 200).equals("0.5"));
        check("n=2 (k=2 < 3) -> middle only", run(f, 500, 200).equals("0.5"));
        check("n=4 -> 1/2, 1/4, 3/4", run(f, 900, 200).equals("0.5,0.25,0.75"));
        check("n=7 rounds down to k=4", run(f, 1500, 200).equals("0.5,0.25,0.75"));
        check("n=8 -> 7 picks, eighths last", run(f, 1700, 200).equals("0.5,0.25,0.75,0.125,0.375,0.625,0.875"));
        check("zero length -> none", run(f, 0, 200).isEmpty());
        float[] o = new float[3];
        boolean ok = (boolean) p.invoke(null, new float[]{0, 0, 1, 0, 1, 1}, 0.75f, o);
        check("pointAt 3/4 of L path = (1,0.5) on segment 1", ok && o[0] == 1 && o[1] == 0.5f && o[2] == 1);
        ok = (boolean) p.invoke(null, new float[]{0, 0, 0, 0, 2, 0}, 0.5f, o);
        check("pointAt skips zero-length segment", ok && o[0] == 1 && o[2] == 1);
        System.out.println(fails == 0 ? "ALL PASS" : fails + " FAILED"); System.exit(fails == 0 ? 0 : 1);
    }
}
