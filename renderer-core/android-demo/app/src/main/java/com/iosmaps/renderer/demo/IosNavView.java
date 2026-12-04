package com.iosmaps.renderer.demo;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * IosNavView — "iOS turn-by-turn" screen: a full-screen overlay drawn over the native map, opened with the
 * "Nav" button in MapActivity's bottom row and closed with the red "End" button in its bottom tray.
 *
 * What it shows (iOS 26 Maps navigation look; values from REA reverse slice of Maps.app 24B156 + MapKit,
 * see Codex scaffold NAV_LOOK_DATA_SLICE.md):
 *  - maneuverBanner      — rounded card at the top: big turn arrow on the left (MapKit arrow outlines,
 *                          IosNavArrows), distance line + road-name line on the right.
 *  - laneStrip           — small row of lane arrows under the banner (lane width 60 / 51 pt, height <= 25).
 *  - speedLimitSign      — white rounded sign, right column top.
 *  - floatingButtons     — round 60x60 buttons, right column (overview, audio, report), 10 pt apart.
 *  - etaTray             — bottom card: arrival time / time left / distance; tap it to expand and show the
 *                          red 60 pt "End" button.
 * Data: a built-in demo guidance sequence (DemoStep) that steps through every maneuver kind so the look can be
 * judged without a route. Real route data (open-source routing) plugs into the same NavState later.
 *
 * Every number below is tagged with where it came from. Things NOT extracted from iOS are marked STAND-IN
 * (grep STAND-IN) and are open items, not iOS values.
 * Logging: DiagLog lines "iosnav ..." (auto-uploaded by the existing DiagLog pipeline in diagnostics builds).
 * Status: compile-only; phone look and taps UNVERIFIED.
 */
final class IosNavView extends FrameLayout {

    /** One guidance instruction (the "data" the screens need). */
    static final class DemoStep {
        final String arrow, road; final float meters; final String[] lanes; final int laneHighlight;
        DemoStep(String arrow, String road, float meters, String[] lanes, int laneHighlight) {
            this.arrow = arrow; this.road = road; this.meters = meters; this.lanes = lanes; this.laneHighlight = laneHighlight;
        }
    }

    private static final DemoStep[] DEMO = {
            new DemoStep("right", "Market St", 400, new String[]{"straight", "straight", "right"}, 2),
            new DemoStep("straight", "Van Ness Ave", 800, new String[]{"left", "straight", "straight"}, 1),
            new DemoStep("left", "Geary Blvd", 300, new String[]{"left", "left", "straight"}, 0),
            new DemoStep("merge_right", "US-101 N", 600, null, -1),
            new DemoStep("exit_right", "Exit 433B · Lombard St", 900, new String[]{"straight", "straight", "exit_right"}, 2),
            new DemoStep("merge_left", "Lombard St", 250, null, -1),
            new DemoStep("uturn_rhd0", "Lombard St", 150, null, -1),
            new DemoStep("arrival", "Destination", 120, null, -1),
    };

    // ---- UIKit light-mode system colours (UIColor documentation values) ----
    private static final int LABEL = 0xFF000000;                 // labelColor
    private static final int SECONDARY_LABEL = 0x993C3C43;       // secondaryLabelColor
    private static final int TERTIARY_FILL = 0x1F767680;         // tertiarySystemFillColor
    private static final int SYSTEM_RED = 0xFFFF3B30;            // systemRedColor
    // SignStyle -foregroundColor = colorWithWhite:0.2 alpha:1 (Maps 0x100628594)
    private static final int SIGN_FG = Color.rgb(51, 51, 51);
    // STAND-IN: banner card background/corner and NavigationMaterialColor (asset catalog) were not extracted.
    private static final int BANNER_BG_STANDIN = 0xF7FFFFFF;
    private static final float BANNER_RADIUS_STANDIN = 16f;
    private static final int MATERIAL_STANDIN = 0xEBF2F2F7;

    private final IosNavArrows arrows;
    private final float dp;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final ArrowView bannerArrow;
    private final TextView distance, road, etaArrival, etaLeft, etaDistance;
    private final LaneStrip lanes;
    private final LinearLayout tray, endRow;
    private Runnable onEnd;
    private int step; private float metersLeft; private long tripSeconds = 23 * 60; private float tripMeters = 12_400;
    private boolean running;

    IosNavView(Context ctx) {
        super(ctx);
        dp = ctx.getResources().getDisplayMetrics().density;   // 1 iOS pt == 1 Android dp
        arrows = new IosNavArrows(ctx.getAssets());
        setClickable(false);   // map underneath keeps receiving pans/zooms

        // ---------------- maneuverBanner: rounded card, top of screen ----------------
        LinearLayout banner = new LinearLayout(ctx);
        banner.setOrientation(LinearLayout.HORIZONTAL);
        banner.setBackground(round(BANNER_BG_STANDIN, BANNER_RADIUS_STANDIN, BANNER_RADIUS_STANDIN, BANNER_RADIUS_STANDIN, BANNER_RADIUS_STANDIN));
        banner.setElevation(6 * dp);
        // NavSignLayoutBase -contentSideMarginForSign: = 17.5 pt
        banner.setPadding(px(17.5f), 0, px(17.5f), 0);
        // NavManeverSignLayoutBase -maneuverViewSizeForSign: = 48 x 58; -maneuverViewTopMarginForSign: = 22.5
        bannerArrow = new ArrowView(ctx, 58f);
        LinearLayout.LayoutParams arrowLp = new LinearLayout.LayoutParams(px(48), px(58));
        arrowLp.topMargin = px(22.5f);
        arrowLp.bottomMargin = px(22.5f);
        banner.addView(bannerArrow, arrowLp);
        LinearLayout text = new LinearLayout(ctx);
        text.setOrientation(LinearLayout.VERTICAL);
        text.setPadding(px(12), 0, 0, 0);   // STAND-IN: arrow-to-text gap not extracted
        // distanceLine — big bold "0.2 mi" line. NavManeverSignLayoutBase preferredFont = system 27 Heavy.
        distance = label(ctx, 27, Typeface.create("sans-serif", Typeface.BOLD), SIGN_FG);
        // roadNameLine — road / instruction line. NavManeverSignLayoutBase alternate font = system 24 Medium.
        road = label(ctx, 24, Typeface.create("sans-serif-medium", Typeface.NORMAL), SIGN_FG);
        road.setMaxLines(2);
        text.addView(distance);
        text.addView(road);
        LinearLayout.LayoutParams textLp = new LinearLayout.LayoutParams(0, -2, 1f);
        textLp.gravity = Gravity.CENTER_VERTICAL;
        banner.addView(text, textLp);
        FrameLayout.LayoutParams bannerLp = new FrameLayout.LayoutParams(-1, -2, Gravity.TOP);
        bannerLp.setMargins(px(8), px(8), px(8), 0);   // STAND-IN: sign container insets not extracted
        addView(banner, bannerLp);

        // ---------------- laneStrip: row of lane arrows under the banner ----------------
        lanes = new LaneStrip(ctx);
        FrameLayout.LayoutParams laneLp = new FrameLayout.LayoutParams(-2, px(25 + 16), Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        laneLp.topMargin = px(8 + 103 + 6);   // under the banner card (58 + 2*22.5 = 103 pt tall)
        addView(lanes, laneLp);

        // ---------------- right column: speedLimitSign + floatingButtons ----------------
        LinearLayout column = new LinearLayout(ctx);
        column.setOrientation(LinearLayout.VERTICAL);
        column.setGravity(Gravity.CENTER_HORIZONTAL);
        column.addView(new SpeedSign(ctx, 35), new LinearLayout.LayoutParams(px(52), px(64)));
        // NavIndicatorsViewController: buttons 60x60 (constraintEqualToConstant 60), stack spacing 10,
        // corner radius 30, tint labelColor, shadow radius 1, background NavigationMaterialColor.
        String[][] buttons = {{"⤢", "Overview"}, {"🔊", "Audio"}, {"⚠", "Report"}};
        for (String[] b : buttons) {
            TextView btn = label(ctx, 22, Typeface.DEFAULT, LABEL);   // STAND-IN glyphs: SF Symbols are not on Android
            btn.setText(b[0]);
            btn.setGravity(Gravity.CENTER);
            btn.setContentDescription(b[1]);
            btn.setBackground(round(MATERIAL_STANDIN, 30, 30, 30, 30));
            btn.setElevation(1 * dp);
            btn.setOnClickListener(v -> DiagLog.log("iosnav button " + b[1]));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(px(60), px(60));
            lp.topMargin = px(10);
            column.addView(btn, lp);
        }
        FrameLayout.LayoutParams colLp = new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.END);
        colLp.setMargins(0, px(8 + 103 + 6 + 41 + 8), px(16), 0);   // IOSRecenterButtonPadding = 16
        addView(column, colLp);

        // ---------------- etaTray: bottom card ----------------
        tray = new LinearLayout(ctx);
        tray.setOrientation(LinearLayout.VERTICAL);
        // NavTrayMetrics: cornerRadius 14, defaultHorizontalPadding 16, defaultVerticalPadding 16
        tray.setBackground(round(0xFFFFFFFF, 14, 14, 0, 0));
        tray.setElevation(8 * dp);
        tray.setPadding(px(16), px(16), px(16), px(16));
        LinearLayout header = new LinearLayout(ctx);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_HORIZONTAL);
        // NavTrayMetrics: minimizedHeaderHorizontalPadding 20, minimizedHeaderVerticalPadding 24
        header.setPadding(px(20), px(24) - px(16), px(20), px(24) - px(16));
        etaArrival = trayValue(ctx, header, "arrival", false);
        etaLeft = trayValue(ctx, header, "min", true);
        etaDistance = trayValue(ctx, header, "mi", true);
        tray.addView(header);
        // endButton — red capsule "End": NavTrayMetrics endButtonHeight 60, Title2 Bold, systemWhite on systemRed,
        // endButtonTopPadding 20, endButtonBottomPadding 0. Hidden until the tray is tapped (expanded).
        endRow = new LinearLayout(ctx);
        endRow.setOrientation(LinearLayout.VERTICAL);
        TextView end = label(ctx, 22, Typeface.create("sans-serif", Typeface.BOLD), 0xFFFFFFFF);
        end.setText("End");
        end.setGravity(Gravity.CENTER);
        end.setBackground(round(SYSTEM_RED, 30, 30, 30, 30));   // STAND-IN: End button corner radius not extracted
        end.setOnClickListener(v -> { DiagLog.log("iosnav end tapped"); if (onEnd != null) onEnd.run(); });
        LinearLayout.LayoutParams endLp = new LinearLayout.LayoutParams(-1, px(60));
        endLp.topMargin = px(20);
        endRow.addView(end, endLp);
        endRow.setVisibility(GONE);
        tray.addView(endRow);
        header.setOnClickListener(v -> {
            boolean open = endRow.getVisibility() != VISIBLE;
            endRow.setVisibility(open ? VISIBLE : GONE);
            DiagLog.log("iosnav tray " + (open ? "expanded" : "collapsed"));
        });
        addView(tray, new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM));
    }

    void setOnEnd(Runnable r) { onEnd = r; }

    /** Starts the demo guidance from the first step. */
    void start() {
        step = 0; metersLeft = DEMO[0].meters; tripSeconds = 23 * 60; tripMeters = 12_400;
        endRow.setVisibility(GONE);
        running = true;
        DiagLog.log("iosnav start demo steps=" + DEMO.length + " arrowsLoaded=" + arrows.has("straight"));
        show();
        ui.removeCallbacks(tick);
        ui.postDelayed(tick, 100);
    }

    void stop() { running = false; ui.removeCallbacks(tick); DiagLog.log("iosnav stop step=" + step); }

    // 100 ms demo clock: ~25 m/s simulated speed, next step when the distance reaches 0.
    private final Runnable tick = new Runnable() {
        @Override public void run() {
            if (!running) return;
            metersLeft -= 2.5f; tripMeters = Math.max(0, tripMeters - 2.5f);
            if (tripSeconds > 0 && Math.random() < 0.1) tripSeconds--;
            if (metersLeft <= 0) {
                step = (step + 1) % DEMO.length;
                metersLeft = DEMO[step].meters;
                DiagLog.log("iosnav step=" + step + " arrow=" + DEMO[step].arrow);
            }
            show();
            ui.postDelayed(this, 100);
        }
    };

    private void show() {
        DemoStep s = DEMO[step];
        bannerArrow.setKind(s.arrow);
        distance.setText(formatDistance(metersLeft));
        road.setText(s.road);
        lanes.setLanes(s.lanes, s.laneHighlight);
        long eta = System.currentTimeMillis() + tripSeconds * 1000L;
        etaArrival.setText(android.text.format.DateFormat.format("H:mm", eta));
        etaLeft.setText(String.valueOf(Math.max(1, tripSeconds / 60)));
        etaDistance.setText(String.format(java.util.Locale.US, "%.1f", tripMeters / 1609.344f));
    }

    private static String formatDistance(float meters) {
        float feet = meters * 3.28084f;
        if (feet < 1000) return Math.max(50, Math.round(feet / 50f) * 50) + " ft";
        return String.format(java.util.Locale.US, "%.1f mi", meters / 1609.344f);
    }

    // trayStackedValue — value on top (labelColor, min 18) over a small title (Title3 Regular secondaryLabel,
    // min 14); NavTrayMetrics minimizedValueToTitlePadding -3, minimizedValueInterLabelPadding 30.
    private TextView trayValue(Context ctx, LinearLayout row, String title, boolean gapBefore) {
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setGravity(Gravity.CENTER_HORIZONTAL);
        TextView value = label(ctx, 22, Typeface.create("sans-serif", Typeface.BOLD), LABEL);   // STAND-IN size: only min 18 extracted
        TextView t = label(ctx, 20, Typeface.DEFAULT, SECONDARY_LABEL);   // Title3 = 20 pt at default text size
        t.setText(title);
        box.addView(value);
        LinearLayout.LayoutParams tl = new LinearLayout.LayoutParams(-2, -2);
        tl.topMargin = px(-3);
        box.addView(t, tl);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-2, -2);
        if (gapBefore) lp.leftMargin = px(30);
        row.addView(box, lp);
        return value;
    }

    private TextView label(Context ctx, float pt, Typeface tf, int color) {
        TextView v = new TextView(ctx);
        v.setTextSize(TypedValue.COMPLEX_UNIT_DIP, pt);   // pt -> dp, not scaled by the user's font size
        v.setTypeface(tf);
        v.setTextColor(color);
        v.setIncludeFontPadding(false);
        return v;
    }

    private GradientDrawable round(int color, float tl, float tr, float br, float bl) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(color);
        g.setCornerRadii(new float[]{tl * dp, tl * dp, tr * dp, tr * dp, br * dp, br * dp, bl * dp, bl * dp});
        return g;
    }

    private int px(float pt) { return Math.round(pt * dp); }

    /** maneuverArrow — the big dark turn arrow in the banner (MapKit outline, SignStyle foreground colour). */
    private final class ArrowView extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final float refPt; private String kind = "straight"; private Path cached; private int cw, ch;
        ArrowView(Context c, float refPt) { super(c); this.refPt = refPt; paint.setColor(SIGN_FG); }
        void setKind(String k) { if (!k.equals(kind)) { kind = k; cached = null; invalidate(); } }
        @Override protected void onDraw(Canvas c) {
            if (cached == null || cw != getWidth() || ch != getHeight()) {
                cw = getWidth(); ch = getHeight();
                cached = arrows.fitCentered(kind, refPt * dp, cw, ch);
            }
            if (cached != null) c.drawPath(cached, paint);
        }
    }

    /**
     * laneStrip — one arrow per lane; the lanes you need are dark, the others dimmed
     * (SignStyle dimmedForegroundColor = RGB 0.231,0.255,0.279). Lane width 60 pt (51 when scale <= 2),
     * height <= 25 pt (NavSignLaneGuidanceView -layoutSubviews).
     * STAND-IN: iOS lane glyphs come from VectorKit lane artwork (not extracted); the maneuver outlines are
     * reused here.
     */
    private final class LaneStrip extends View {
        private final Paint on = new Paint(Paint.ANTI_ALIAS_FLAG), off = new Paint(Paint.ANTI_ALIAS_FLAG);
        private String[] laneKinds; private int highlight = -1;
        LaneStrip(Context c) {
            super(c);
            on.setColor(SIGN_FG);
            off.setColor(Color.rgb(Math.round(0.231f * 255), Math.round(0.255f * 255), Math.round(0.279f * 255)));
            off.setAlpha(90);
            setBackground(round(BANNER_BG_STANDIN, 10, 10, 10, 10));
        }
        void setLanes(String[] l, int h) {
            laneKinds = l; highlight = h;
            setVisibility(l == null ? GONE : VISIBLE);
            requestLayout(); invalidate();
        }
        @Override protected void onMeasure(int w, int h) {
            float laneW = (dp <= 2f ? 51 : 60) * dp;
            int n = laneKinds == null ? 0 : laneKinds.length;
            setMeasuredDimension(Math.round(n * laneW), px(25 + 16));
        }
        @Override protected void onDraw(Canvas c) {
            if (laneKinds == null) return;
            float laneW = getWidth() / (float) laneKinds.length;
            for (int i = 0; i < laneKinds.length; i++) {
                Path p = arrows.fitCentered(laneKinds[i], 25 * dp, laneW, getHeight());
                if (p == null) continue;
                c.save(); c.translate(i * laneW, 0);
                c.drawPath(p, i == highlight ? on : off);
                c.restore();
            }
        }
    }

    /**
     * speedLimitSign — white rounded rectangle with "SPEED LIMIT" and the number (US style).
     * STAND-IN: iOS draws this with a VectorKit shield image (SpeedLimitView shieldSize 4); artwork not extracted.
     */
    private final class SpeedSign extends View {
        private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), stroke = new Paint(Paint.ANTI_ALIAS_FLAG), txt = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final int limit;
        SpeedSign(Context c, int limit) {
            super(c); this.limit = limit;
            fill.setColor(0xFFFFFFFF); stroke.setColor(0xFF000000); stroke.setStyle(Paint.Style.STROKE); stroke.setStrokeWidth(2 * dp);
            txt.setColor(0xFF000000); txt.setTextAlign(Paint.Align.CENTER); txt.setTypeface(Typeface.create("sans-serif", Typeface.BOLD));
            setElevation(2 * dp);
        }
        @Override protected void onDraw(Canvas c) {
            float w = getWidth(), h = getHeight(), r = 6 * dp, i = 2 * dp;
            c.drawRoundRect(i, i, w - i, h - i, r, r, fill);
            c.drawRoundRect(i + 2 * dp, i + 2 * dp, w - i - 2 * dp, h - i - 2 * dp, r - 2 * dp, r - 2 * dp, stroke);
            txt.setTextSize(8 * dp); c.drawText("SPEED", w / 2, 16 * dp, txt); c.drawText("LIMIT", w / 2, 25 * dp, txt);
            txt.setTextSize(24 * dp); c.drawText(String.valueOf(limit), w / 2, h - 12 * dp, txt);
        }
    }
}
