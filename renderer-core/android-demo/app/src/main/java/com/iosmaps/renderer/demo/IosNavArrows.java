package com.iosmaps.renderer.demo;

import android.content.res.AssetManager;
import android.graphics.Path;
import android.graphics.RectF;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.util.HashMap;
import java.util.Map;

/**
 * IosNavArrows — the iOS turn-by-turn maneuver arrow outlines (straight, left/right turn, U-turn,
 * merge, exit ramp, arrival, proceed-to-route) as Android Paths.
 *
 * Where the shapes come from: assets/ios_nav_arrows.json was produced by running MapKit 24B156's own
 * arrow builders (_MKArrowAppend*ToPathInRect, _MKArrowCreateBezierPathsFor*WithSize) in an ARM64
 * emulator (Codex scaffold dir arrow-emu/emu_arrows.py) with MapKit's default maneuver metrics
 * (_MKDefaultGuidanceManeuverMetrics: 56x56 pt box, 7 pt stem). Arcs were flattened to cubic curves the
 * way CGPath stores them. Units are points, y down.
 *
 * How iOS places it: Maps scales the metrics to the 58x58 reference (SignStyle
 * arrowMetricsForStyle:scaledToMatchReferenceSize:) and centers the path's bounding box in the maneuver
 * view (MKManeuverArrowPaths returns the bounding-box center). {@link #fitCentered} does the same.
 * Known difference: iOS rounds the scaled metrics to the pixel grid before building; we scale the
 * finished outline linearly (sub-pixel difference).
 *
 * Used by: IosNavView (banner arrow + lane strip). Status: compile-only; phone look UNVERIFIED.
 */
final class IosNavArrows {
    private final Map<String, Path> paths = new HashMap<>();
    private final Map<String, RectF> bounds = new HashMap<>();

    IosNavArrows(AssetManager assets) {
        try (InputStream in = assets.open("ios_nav_arrows.json")) {
            ByteArrayOutputStream buf = new ByteArrayOutputStream();
            byte[] b = new byte[8192];
            for (int n; (n = in.read(b)) > 0; ) buf.write(b, 0, n);
            JSONObject man = new JSONObject(buf.toString("UTF-8")).getJSONObject("maneuvers");
            for (java.util.Iterator<String> it = man.keys(); it.hasNext(); ) {
                String key = it.next();
                Path p = toPath(man.getJSONArray(key));
                RectF r = new RectF();
                p.computeBounds(r, true);
                paths.put(key, p);
                bounds.put(key, r);
            }
            DiagLog.log("iosnav arrows loaded=" + paths.size());
        } catch (Exception e) {
            DiagLog.log("iosnav arrows load FAILED " + e);   // view falls back to drawing nothing
        }
    }

    private static Path toPath(JSONArray cmds) throws org.json.JSONException {
        Path p = new Path();   // nonzero winding, the CGContextFillPath default
        for (int i = 0; i < cmds.length(); i++) {
            JSONArray c = cmds.getJSONArray(i);
            switch (c.getString(0)) {
                case "M": p.moveTo((float) c.getDouble(1), (float) c.getDouble(2)); break;
                case "L": p.lineTo((float) c.getDouble(1), (float) c.getDouble(2)); break;
                case "Q": p.quadTo((float) c.getDouble(1), (float) c.getDouble(2), (float) c.getDouble(3), (float) c.getDouble(4)); break;
                case "C": p.cubicTo((float) c.getDouble(1), (float) c.getDouble(2), (float) c.getDouble(3),
                        (float) c.getDouble(4), (float) c.getDouble(5), (float) c.getDouble(6)); break;
                case "Z": p.close(); break;
                default: break;
            }
        }
        return p;
    }

    boolean has(String kind) { return paths.containsKey(kind); }

    /**
     * Returns the maneuver outline scaled by (refSizePx / 56) and with its bounding box centered in a
     * w x h box at (0,0) — the iOS placement. Null if the kind is unknown or the asset failed to load.
     */
    Path fitCentered(String kind, float refSizePx, float w, float h) {
        Path src = paths.get(kind);
        RectF b = bounds.get(kind);
        if (src == null || b == null) return null;
        float s = refSizePx / 56f;
        android.graphics.Matrix m = new android.graphics.Matrix();
        m.setTranslate(-b.centerX(), -b.centerY());
        m.postScale(s, s);
        m.postTranslate(w / 2f, h / 2f);
        Path out = new Path();
        src.transform(m, out);
        return out;
    }
}
