package com.iosmaps.renderer.demo;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.HashSet;
import java.util.List;

/** Purpose: catch cold neighbouring requests at the captured Manhattan viewport.
 * Invocation: host Java CLI with TileRequestPlan and TileKey, no Android framework.
 * Contract: uses the app's recorded z12 centre1205.5/1539.5 and visible bounds
 * x1204..1206/y1537..1541. Checks planning only, not network or device frame time.
 * Verification: visible-only baseline queues0/5 east neighbours; border queues5/5
 * while retaining visible priority, uniqueness, geography and the32-tile budget.
 */
final class TileRequestPlanProbe {
    public static void main(String[] args) {
        List<TileKey> visible = new ArrayList<>();
        for (int y = 1537; y <= 1541; y++) for (int x = 1204; x <= 1206; x++) {
            visible.add(new TileKey(12, x, y));
        }
        visible.sort(Comparator.comparingDouble(k -> (k.x - 1205.0) * (k.x - 1205.0)
                + (k.y - 1539.0) * (k.y - 1539.0)));
        List<TileKey> planned = TileRequestPlan.withBorder(visible, 12, 1204, 1206, 1537, 1541,
                1205.5, 1539.5, 1, 32);
        if (!planned.subList(0, visible.size()).equals(visible) || planned.size() > 32
                || new HashSet<>(planned).size() != planned.size()) throw new AssertionError("Request order/budget changed");
        int before = 0, after = 0;
        for (int y = 1537; y <= 1541; y++) {
            TileKey entering = new TileKey(12, 1207, y);
            if (visible.contains(entering)) before++;
            if (planned.contains(entering)) after++;
        }
        if (before != 0 || after != 5) throw new AssertionError("Entering east column was not prepared");
        for (TileKey key : planned) if (key.z != 12 || key.x < 1203 || key.x > 1207
                || key.y < 1536 || key.y > 1542) throw new AssertionError("Outside one-tile border");
        if (!TileRequestPlan.withBorder(visible, 12, 1204, 1206, 1537, 1541,
                1205.5, 1539.5, 1, visible.size()).equals(visible)) throw new AssertionError("No-spare-slot policy changed");
        System.out.println("PASS visible=15 requested=" + planned.size() + " east_before=0/5 east_after=5/5 capacity=32");
    }
}
