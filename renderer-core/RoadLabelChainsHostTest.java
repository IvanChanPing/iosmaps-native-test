import java.lang.reflect.*;

/** Host check for RoadLabelChains (iOS LabelLineZSet::connectEntries stitching).
 * Run: javac -d out RoadLabelChainsHostTest.java android-demo/app/src/main/java/com/iosmaps/renderer/demo/RoadLabelChains.java
 *      java -cp out RoadLabelChainsHostTest */
public class RoadLabelChainsHostTest {
    static int fails;
    static void check(String n, boolean ok) { System.out.println((ok ? "PASS " : "FAIL ") + n); if (!ok) fails++; }
    public static void main(String[] a) throws Exception {
        Class<?> c = Class.forName("com.iosmaps.renderer.demo.RoadLabelChains");
        Constructor<?> k = c.getDeclaredConstructor(float[][].class); k.setAccessible(true);
        Field chains = c.getDeclaredField("chains"), chainOf = c.getDeclaredField("chainOf");
        Method seg = c.getDeclaredMethod("chainSegment", int.class, int.class, int.class);
        for (AccessibleObject o : new AccessibleObject[]{chains, chainOf, seg}) o.setAccessible(true);
        // Three blocks of one street, second stored reversed: one chain of 4 vertices.
        Object r = k.newInstance((Object) new float[][]{{0,0, 1,0}, {2,0, 1,0}, {2,0, 3,0}});
        float[][] ch = (float[][]) chains.get(r); int[] of = (int[]) chainOf.get(r);
        check("3 pieces -> 1 chain", ch.length == 1 && of[0] == 0 && of[1] == 0 && of[2] == 0);
        check("chain is 0..3 along x", ch[0].length == 8 && ch[0][0] == 0 && ch[0][6] == 3);
        check("reversed piece segment maps to chain segment 1", (int) seg.invoke(r, 1, 0, 2) == 1);
        // Two ends pointing the same way (dot > 0) must NOT join (iOS: dot <= 0 only).
        r = k.newInstance((Object) new float[][]{{0,0, 1,0}, {0,0, 1,0.1f}});
        check("same-direction ends stay separate", ((float[][]) chains.get(r)).length == 2);
        // T junction: three ends at one point -> the straight pair joins, the side street stays alone.
        r = k.newInstance((Object) new float[][]{{0,0, 1,0}, {1,0, 2,0}, {1,0, 1,1}});
        ch = (float[][]) chains.get(r); of = (int[]) chainOf.get(r);
        check("T junction: straight pieces joined", of[0] == of[1] && of[2] != of[0] && ch[of[0]].length == 6);
        // Sharp 135-degree turn (dot > 0) is refused, as in iOS: triangle splits.
        r = k.newInstance((Object) new float[][]{{0,0, 1,0}, {1,0, 1,1}, {1,1, 0,0}});
        check("sharp turn not joined", ((float[][]) chains.get(r)).length == 2);
        // Closed square loop (90-degree corners, dot = 0) joins fully and terminates.
        r = k.newInstance((Object) new float[][]{{0,0, 1,0}, {1,0, 1,1}, {1,1, 0,1}, {0,1, 0,0}});
        check("square loop -> one chain", ((float[][]) chains.get(r)).length == 1);
        // Cross-tile: neighbour tile's piece shifted +1 tile, edge points 0.0005 tile apart.
        Constructor<?> k2 = c.getDeclaredConstructor(float[][].class, float.class); k2.setAccessible(true);
        float[][] edge = {{0.5f,0.5f, 1.0f,0.5f}, {1.0005f,0.5f, 1.5f,0.5f}};
        check("tile edge joined at eps 1e-3", ((float[][]) chains.get(k2.newInstance(edge, 1e-3f))).length == 1);
        check("tile edge NOT joined at in-tile eps", ((float[][]) chains.get(k.newInstance((Object) edge))).length == 2);
        System.out.println(fails == 0 ? "ALL PASS" : fails + " FAILED"); System.exit(fails == 0 ? 0 : 1);
    }
}
