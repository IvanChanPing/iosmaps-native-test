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
import android.content.SharedPreferences;
import android.speech.tts.TextToSpeech;
import android.transition.ChangeBounds;
import android.transition.TransitionManager;
import android.view.animation.PathInterpolator;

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
            new DemoStep("reroute", "Rerouting…", 120, null, -1),
            new DemoStep("uturn_rhd0", "Lombard St", 150, null, -1),
            new DemoStep("arrival", "Destination", 120, null, -1),
    };

    // ---- iOS animation timing (REA, Maps.app 24B156) ----
    // GroupAnimation +defaultAnimationDuration returns 0.25 s; GroupAnimation init uses it, options 0 (UIKit default
    // ease-in-out curve), no bounce damping unless a caller sets one. ChromeContextTransition (map -> nav), NavSignView
    // setSignLayoutDelegate:withAnimation: (banner content change) and NavIndicatorsViewController setControlsHidden
    // (0.25) all run through it. UIKit ease-in-out = cubic-bezier(0.42, 0, 0.58, 1).
    static final long IOS_ANIM_MS = 250;
    static final PathInterpolator IOS_EASE_IN_OUT = new PathInterpolator(0.42f, 0f, 0.58f, 1f);

    // ---- ETA card (CardAnimation type 2 "default") timing — REA/disassembly of iOS 24B156 ----
    // Maps CardAnimation -applyWithAnimations: type 2 calls +[UIView _animateUsingDefaultDampedSpringWithDelay:
    // initialSpringVelocity:options:animations:completion:] (selref read via REA). UIKitCore reads its defaults
    // _UIViewDefaultSpringMass/Stiffness/Damping = 3 / 1000 / 500 (only overridden by a user-defaults debug key) and
    // gets the duration from _durationOfSpringAnimation: for damping ratio >= 1 it uses the critically-damped settle
    // time to 0.1% (ln 1000) = 0.5058 s at velocity 0. The spring state never sets _allowsOverdamping (stays NO), so the
    // motion is the critically damped curve x(t) = 1 - (1 + w t) e^(-w t), w = sqrt(1000/3) = 18.257 /s.
    // We play that exact curve as a fixed timing curve (sampled path, tween-style — no physics animation).
    // UNVERIFIED: Maps' initialVelocity for the tray (assumed 0) and the curve on a real iPhone screen.
    static final long IOS_CARD_MS = 506;
    static final PathInterpolator IOS_CARD_CURVE = cardCurve();

    private static PathInterpolator cardCurve() {
        double w = Math.sqrt(1000.0 / 3.0), d = 0.5058237870785645;
        double end = 1 - (1 + w * d) * Math.exp(-w * d);
        Path p = new Path();
        p.moveTo(0f, 0f);
        for (int i = 1; i <= 64; i++) {
            double t = d * i / 64.0;
            p.lineTo(i / 64f, (float) ((1 - (1 + w * t) * Math.exp(-w * t)) / end));
        }
        return new PathInterpolator(p);
    }

    // ---- Navigation settings: iOS NSUserDefaults key names (DrivePreferences / MapsSettings / AudioPreferences) ----
    static final String KEY_AVOID_TOLLS = "MapsDefaultAvoidTollsKey";
    static final String KEY_AVOID_HIGHWAYS = "MapsDefaultAvoidHighwaysKey";
    static final String KEY_DISTANCE_UNITS = "DistanceUnits";                       // FromLocale | Metric | Imperial
    static final String KEY_VOICE_LEVEL = "NavigationVoiceGuidanceLevelDriving";   // 0 all, 1 alerts only, 2 muted
    // NavAudioControlFactory titles: unmuted / alerts only / muted
    static final String[] VOICE_LEVEL_NAMES = {"All Voice Guidance", "Alerts Only", "No Voice Guidance"};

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
    private final LinearLayout bannerContent;   // arrow + text, cross-faded when the next maneuver comes up
    private final TextView audioButton;
    private final LinearLayout settingsPanel;
    private final SharedPreferences prefs;
    private TextToSpeech tts; private boolean ttsReady; private int spokenStep = -1; private boolean spokeNear;
    private int shownStep = -1;
    private LinearLayout rerouteRow;        // reroutingBanner content: spinner + "Rerouting…"
    private LinearLayout categoryList;      // searchAlongRouteList card
    private LinearLayout incidentCard;      // trafficIncidentCard
    private boolean incidentShown;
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
        prefs = ctx.getSharedPreferences("ios-nav-settings", Context.MODE_PRIVATE);

        // ---------------- maneuverBanner: rounded card, top of screen ----------------
        LinearLayout banner = new LinearLayout(ctx);
        banner.setOrientation(LinearLayout.HORIZONTAL);
        banner.setBackground(round(BANNER_BG_STANDIN, BANNER_RADIUS_STANDIN, BANNER_RADIUS_STANDIN, BANNER_RADIUS_STANDIN, BANNER_RADIUS_STANDIN));
        banner.setElevation(6 * dp);
        // NavSignLayoutBase -contentSideMarginForSign: = 17.5 pt
        banner.setPadding(px(17.5f), 0, px(17.5f), 0);
        // NavManeverSignLayoutBase -maneuverViewSizeForSign: = 48 x 58; -maneuverViewTopMarginForSign: = 22.5
        bannerContent = new LinearLayout(ctx);
        bannerContent.setOrientation(LinearLayout.HORIZONTAL);
        banner.addView(bannerContent, new LinearLayout.LayoutParams(-1, -2));
        bannerArrow = new ArrowView(ctx, 58f);
        LinearLayout.LayoutParams arrowLp = new LinearLayout.LayoutParams(px(48), px(58));
        arrowLp.topMargin = px(22.5f);
        arrowLp.bottomMargin = px(22.5f);
        bannerContent.addView(bannerArrow, arrowLp);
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
        bannerContent.addView(text, textLp);
        // reroutingBanner — replaces arrow + text while a new route is fetched (NavManeuverReroutingView):
        // 30x30 activity spinner, 16 pt gap, "Rerouting…" system 30 pt (weight STAND-IN medium), shrinks to 70% to fit.
        rerouteRow = new LinearLayout(ctx);
        rerouteRow.setOrientation(LinearLayout.HORIZONTAL);
        rerouteRow.setGravity(Gravity.CENTER_VERTICAL);
        rerouteRow.setPadding(0, px(36), 0, px(36));
        android.widget.ProgressBar spin = new android.widget.ProgressBar(ctx);
        rerouteRow.addView(spin, new LinearLayout.LayoutParams(px(30), px(30)));
        TextView rr = label(ctx, 30, Typeface.create("sans-serif-medium", Typeface.NORMAL), SIGN_FG);
        rr.setText("Rerouting…");
        rr.setAutoSizeTextTypeUniformWithConfiguration(21, 30, 1, TypedValue.COMPLEX_UNIT_DIP);   // min scale 0.7
        rr.setMaxLines(1);
        LinearLayout.LayoutParams rrLp = new LinearLayout.LayoutParams(0, -2, 1f);
        rrLp.leftMargin = px(16);
        rerouteRow.addView(rr, rrLp);
        rerouteRow.setVisibility(GONE);
        banner.addView(rerouteRow, new LinearLayout.LayoutParams(-1, -2));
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
        String[][] buttons = {{"⤢", "Overview"}, {"🔊", "Audio"}, {"⚙", "Settings"}, {"⚠", "Report"}};
        TextView audio = null;
        for (String[] b : buttons) {
            TextView btn = label(ctx, 22, Typeface.DEFAULT, LABEL);   // STAND-IN glyphs: SF Symbols are not on Android
            btn.setText(b[0]);
            btn.setGravity(Gravity.CENTER);
            btn.setContentDescription(b[1]);
            btn.setBackground(round(MATERIAL_STANDIN, 30, 30, 30, 30));
            btn.setElevation(1 * dp);
            btn.setOnClickListener(v -> {
                DiagLog.log("iosnav button " + b[1]);
                if (b[1].equals("Audio")) cycleVoiceLevel();
                else if (b[1].equals("Settings")) toggleSettings();
            });
            if (b[1].equals("Audio")) audio = btn;
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(px(60), px(60));
            lp.topMargin = px(10);
            column.addView(btn, lp);
        }
        audioButton = audio;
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
        // trayActionRows — expanded ETA card rows (NavTrayActionCell): 70 pt tall, 46x46 round icon background
        // (corner 23, tertiarySystemFill), title Body 17 pt (STAND-IN: text style constant not resolved).
        String[][] actions = {{"＋", "Add Stop"}, {"⇪", "Share ETA"}, {"⚠", "Report an Incident"}};
        for (String[] a : actions) {
            LinearLayout row = new LinearLayout(ctx);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            TextView icon = label(ctx, 20, Typeface.DEFAULT, 0xFF007AFF);
            icon.setText(a[0]);
            icon.setGravity(Gravity.CENTER);
            icon.setBackground(round(TERTIARY_FILL, 23, 23, 23, 23));
            row.addView(icon, new LinearLayout.LayoutParams(px(46), px(46)));
            TextView t = label(ctx, 17, Typeface.DEFAULT, LABEL);
            t.setText(a[1]);
            LinearLayout.LayoutParams tLp = new LinearLayout.LayoutParams(0, -2, 1f);
            tLp.leftMargin = px(16);
            row.addView(t, tLp);
            row.setOnClickListener(v -> {
                DiagLog.log("iosnav tray action " + a[1]);
                if (a[1].equals("Add Stop")) fade(categoryList, categoryList.getVisibility() != VISIBLE);
                else if (a[1].equals("Report an Incident")) showIncident();
            });
            endRow.addView(row, new LinearLayout.LayoutParams(-1, px(70)));
        }
        endRow.addView(end, endLp);
        endRow.setVisibility(GONE);
        tray.addView(endRow);
        header.setOnClickListener(v -> {
            boolean open = endRow.getVisibility() != VISIBLE;
            // etaTray open/close: card height change uses the CardAnimation default curve (IOS_CARD_MS / IOS_CARD_CURVE);
            // NavTrayHeaderView -_updateLayout fades header parts between alpha 0.3 and 1 as it expands.
            ChangeBounds grow = new ChangeBounds();
            grow.setDuration(IOS_CARD_MS);
            grow.setInterpolator(IOS_CARD_CURVE);
            TransitionManager.beginDelayedTransition(IosNavView.this, grow);
            endRow.setVisibility(open ? VISIBLE : GONE);
            endRow.setAlpha(open ? 0.3f : 1f);
            if (open) endRow.animate().alpha(1f).setDuration(IOS_CARD_MS).setInterpolator(IOS_CARD_CURVE).start();
            DiagLog.log("iosnav tray " + (open ? "expanded" : "collapsed"));
        });
        addView(tray, new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM));

        // ---------------- searchAlongRouteList: stop categories card (NavCategoryListViewController) ----------------
        // Background NavigationMaterialColor (STAND-IN value), header padding 16; rows (NavCategoryCell) >= 78 pt,
        // 54x54 round icons (corner 27), icon leading 12, icon-to-text 10, content corner 10.
        categoryList = new LinearLayout(ctx);
        categoryList.setOrientation(LinearLayout.VERTICAL);
        categoryList.setBackground(round(MATERIAL_STANDIN, 14, 14, 14, 14));
        categoryList.setElevation(10 * dp);
        categoryList.setPadding(px(16), px(16), px(16), px(16));
        categoryList.setVisibility(GONE);
        String[] catIcons = {"⛽", "🍴", "☕", "P"};
        String[] catNames = {"Gas Stations", "Restaurants", "Coffee", "Parking"};
        int[] catColors = {0xFF0A84FF, 0xFFFF9F0A, 0xFFAC8E68, 0xFF0A84FF};   // STAND-IN category colours
        for (int ci = 0; ci < catNames.length; ci++) {
            final String name = catNames[ci];
            LinearLayout row = new LinearLayout(ctx);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(px(12), 0, 0, 0);
            TextView icon = label(ctx, 24, Typeface.DEFAULT_BOLD, 0xFFFFFFFF);
            icon.setText(catIcons[ci]);
            icon.setGravity(Gravity.CENTER);
            icon.setBackground(round(catColors[ci], 27, 27, 27, 27));
            row.addView(icon, new LinearLayout.LayoutParams(px(54), px(54)));
            TextView t = label(ctx, 17, Typeface.DEFAULT, LABEL);
            t.setText(name);
            LinearLayout.LayoutParams tLp = new LinearLayout.LayoutParams(0, -2, 1f);
            tLp.leftMargin = px(10);
            row.addView(t, tLp);
            row.setOnClickListener(v -> { DiagLog.log("iosnav category " + name); fade(categoryList, false); });
            categoryList.addView(row, new LinearLayout.LayoutParams(-1, px(78)));
        }
        FrameLayout.LayoutParams catLp = new FrameLayout.LayoutParams(-1, -2, Gravity.CENTER);
        catLp.setMargins(px(16), 0, px(16), 0);
        addView(categoryList, catLp);

        // ---------------- trafficIncidentCard: white card for a report ahead (NavTrafficIncident*) ----------------
        // Card corner 30; header: 50x50 artwork, title system 25 pt labelColor, subtitle system 17 pt secondaryLabel,
        // insets 10 / 27 / 22; action buttons row 75 pt tall.
        incidentCard = new LinearLayout(ctx);
        incidentCard.setOrientation(LinearLayout.VERTICAL);
        incidentCard.setBackground(round(0xFFFFFFFF, 30, 30, 30, 30));
        incidentCard.setElevation(12 * dp);
        incidentCard.setPadding(px(22), px(27), px(22), px(10));
        incidentCard.setVisibility(GONE);
        LinearLayout incHead = new LinearLayout(ctx);
        incHead.setOrientation(LinearLayout.HORIZONTAL);
        TextView art = label(ctx, 28, Typeface.DEFAULT, 0xFFFFFFFF);
        art.setText("⚠");
        art.setGravity(Gravity.CENTER);
        art.setBackground(round(0xFFFF9F0A, 25, 25, 25, 25));   // STAND-IN artwork (incident icons not extracted)
        incHead.addView(art, new LinearLayout.LayoutParams(px(50), px(50)));
        LinearLayout incText = new LinearLayout(ctx);
        incText.setOrientation(LinearLayout.VERTICAL);
        TextView incTitle = label(ctx, 25, Typeface.create("sans-serif-medium", Typeface.NORMAL), LABEL);   // weight STAND-IN
        incTitle.setText("Crash Ahead");
        TextView incSub = label(ctx, 17, Typeface.DEFAULT, SECONDARY_LABEL);
        incSub.setText("Reported 5 min ago");
        incText.addView(incTitle); incText.addView(incSub);
        LinearLayout.LayoutParams itLp = new LinearLayout.LayoutParams(0, -2, 1f);
        itLp.leftMargin = px(10);
        incHead.addView(incText, itLp);
        incidentCard.addView(incHead);
        LinearLayout incButtons = new LinearLayout(ctx);
        incButtons.setOrientation(LinearLayout.HORIZONTAL);
        for (String bt : new String[]{"Cleared", "Still Here"}) {
            TextView b = label(ctx, 17, Typeface.create("sans-serif-medium", Typeface.NORMAL), 0xFF007AFF);
            b.setText(bt);
            b.setGravity(Gravity.CENTER);
            b.setOnClickListener(v -> { DiagLog.log("iosnav incident " + bt); fade(incidentCard, false); });
            incButtons.addView(b, new LinearLayout.LayoutParams(0, -1, 1f));
        }
        incidentCard.addView(incButtons, new LinearLayout.LayoutParams(-1, px(75)));
        FrameLayout.LayoutParams incLp = new FrameLayout.LayoutParams(-1, -2, Gravity.CENTER);
        incLp.setMargins(px(16), 0, px(16), 0);
        addView(incidentCard, incLp);

        // ---------------- settingsPanel: white rounded card with the four driving/voice settings ----------------
        // Settings names/values from Maps.app: DrivePreferences (avoid tolls / highways), MapsSettings DistanceUnits
        // (FromLocale | Metric | Imperial), AudioPreferences guidance level (all / alerts only / muted).
        // STAND-IN: this panel's layout/look is not iOS's settings screen (RoutePlanningPreferences UI not extracted).
        settingsPanel = new LinearLayout(ctx);
        settingsPanel.setOrientation(LinearLayout.VERTICAL);
        settingsPanel.setBackground(round(0xFFFFFFFF, 14, 14, 14, 14));
        settingsPanel.setElevation(10 * dp);
        settingsPanel.setPadding(px(16), px(16), px(16), px(16));
        settingsPanel.setVisibility(GONE);
        addSettingRow(ctx, "Avoid Tolls", () -> prefs.getBoolean(KEY_AVOID_TOLLS, false) ? "On" : "Off",
                () -> prefs.edit().putBoolean(KEY_AVOID_TOLLS, !prefs.getBoolean(KEY_AVOID_TOLLS, false)).apply());
        addSettingRow(ctx, "Avoid Highways", () -> prefs.getBoolean(KEY_AVOID_HIGHWAYS, false) ? "On" : "Off",
                () -> prefs.edit().putBoolean(KEY_AVOID_HIGHWAYS, !prefs.getBoolean(KEY_AVOID_HIGHWAYS, false)).apply());
        addSettingRow(ctx, "Distances", () -> unitsLabel(prefs.getString(KEY_DISTANCE_UNITS, "FromLocale")),
                () -> {
                    String u = prefs.getString(KEY_DISTANCE_UNITS, "FromLocale");
                    prefs.edit().putString(KEY_DISTANCE_UNITS, u.equals("FromLocale") ? "Metric" : u.equals("Metric") ? "Imperial" : "FromLocale").apply();
                    show();
                });
        addSettingRow(ctx, "Voice", () -> VOICE_LEVEL_NAMES[voiceLevel()], this::cycleVoiceLevel);
        FrameLayout.LayoutParams setLp = new FrameLayout.LayoutParams(-1, -2, Gravity.CENTER);
        setLp.setMargins(px(24), 0, px(24), 0);
        addView(settingsPanel, setLp);

        // ---------------- voice: Android text-to-speech (iOS speaks from the navd process; voice NOT extracted) ----------------
        tts = new TextToSpeech(ctx, status -> {
            ttsReady = status == TextToSpeech.SUCCESS;
            if (ttsReady) tts.setLanguage(java.util.Locale.US);
            DiagLog.log("iosnav tts ready=" + ttsReady);
        });
        updateAudioButton();
    }

    private interface Label { String get(); }

    // settingRow — one line in settingsPanel: setting name on the left, tappable current value on the right.
    private void addSettingRow(Context ctx, String name, Label value, Runnable change) {
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, px(10), 0, px(10));
        TextView n = label(ctx, 17, Typeface.DEFAULT, LABEL);
        n.setText(name);
        TextView v = label(ctx, 17, Typeface.DEFAULT, 0xFF007AFF);   // UIKit systemBlue
        v.setText(value.get());
        row.addView(n, new LinearLayout.LayoutParams(0, -2, 1f));
        row.addView(v);
        row.setOnClickListener(x -> { change.run(); v.setText(value.get()); DiagLog.log("iosnav setting " + name + "=" + value.get()); });
        settingsPanel.addView(row);
    }

    private static String unitsLabel(String u) { return u.equals("Metric") ? "Kilometres" : u.equals("Imperial") ? "Miles" : "Region default"; }

    private void toggleSettings() {
        boolean open = settingsPanel.getVisibility() != VISIBLE;
        fade(settingsPanel, open);
    }

    private void showIncident() {
        if (incidentCard.getVisibility() != VISIBLE) fade(incidentCard, true);
        speak("Crash reported ahead");
        DiagLog.log("iosnav incident shown");
    }

    private int voiceLevel() { return Math.max(0, Math.min(2, prefs.getInt(KEY_VOICE_LEVEL, 0))); }

    // Audio button cycles iOS's three NavAudioType levels: all -> alerts only -> muted.
    private void cycleVoiceLevel() {
        prefs.edit().putInt(KEY_VOICE_LEVEL, (voiceLevel() + 1) % 3).apply();
        updateAudioButton();
        if (tts != null && voiceLevel() != 0) tts.stop();
        DiagLog.log("iosnav voice level=" + VOICE_LEVEL_NAMES[voiceLevel()]);
    }

    private void updateAudioButton() {
        if (audioButton == null) return;
        int l = voiceLevel();
        audioButton.setText(l == 0 ? "🔊" : l == 1 ? "🔉" : "🔇");   // STAND-IN glyphs for iOS speaker symbols
        audioButton.setContentDescription(VOICE_LEVEL_NAMES[l]);
    }

    /** 0.25 s ease-in-out show/hide used for every nav control (GroupAnimation default). */
    static void fade(View v, boolean show) {
        v.animate().cancel();
        if (show) { v.setAlpha(0f); v.setVisibility(VISIBLE); v.animate().alpha(1f).setDuration(IOS_ANIM_MS).setInterpolator(IOS_EASE_IN_OUT).start(); }
        else v.animate().alpha(0f).setDuration(IOS_ANIM_MS).setInterpolator(IOS_EASE_IN_OUT).withEndAction(() -> v.setVisibility(GONE)).start();
    }

    private void speak(String text) {
        if (!ttsReady || voiceLevel() != 0) return;   // alerts-only / muted: no turn prompts
        tts.speak(text, TextToSpeech.QUEUE_FLUSH, null, "iosnav");
        DiagLog.log("iosnav speak \"" + text + "\"");
    }

    private static String instruction(String arrow, String road) {
        switch (arrow) {
            case "right": return "Turn right onto " + road;
            case "left": return "Turn left onto " + road;
            case "merge_right": case "merge_left": return "Merge onto " + road;
            case "exit_right": return "Take the exit on the right, " + road;
            case "exit_left": return "Take the exit on the left, " + road;
            case "uturn_rhd0": case "uturn_side1": return "Make a U-turn";
            case "arrival": return "Arriving at your destination";
            default: return "Continue on " + road;
        }
    }

    void setOnEnd(Runnable r) { onEnd = r; }

    /** Starts the demo guidance from the first step. */
    void start() {
        step = 0; metersLeft = DEMO[0].meters; tripSeconds = 23 * 60; tripMeters = 12_400;
        endRow.setVisibility(GONE);
        running = true;
        spokenStep = -1; shownStep = -1; incidentShown = false;
        fade(this, true);   // map -> nav: ChromeContextTransition enter animation, 0.25 s ease-in-out
        DiagLog.log("iosnav start demo steps=" + DEMO.length + " arrowsLoaded=" + arrows.has("straight"));
        show();
        ui.removeCallbacks(tick);
        ui.postDelayed(tick, 100);
    }

    void stop() {
        running = false; ui.removeCallbacks(tick);
        if (tts != null) tts.stop();
        DiagLog.log("iosnav stop step=" + step);
    }

    /** Called from MapActivity.onDestroy: release the text-to-speech engine. */
    void release() { stop(); if (tts != null) { tts.shutdown(); tts = null; } }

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
        if (shownStep != step) {
            // Next maneuver: banner content (arrow + text) changes inside the 0.25 s ease-in-out GroupAnimation.
            // The arrow itself is swapped, not morphed (GuidanceManeuverView -setManeuverArtwork: just redraws).
            boolean first = shownStep < 0;
            shownStep = step;
            Runnable swap = () -> {
                boolean rerouting = s.arrow.equals("reroute");
                bannerContent.setVisibility(rerouting ? GONE : VISIBLE);
                rerouteRow.setVisibility(rerouting ? VISIBLE : GONE);
                if (!rerouting) { bannerArrow.setKind(s.arrow); road.setText(s.road); }
                lanes.setLanes(s.lanes, s.laneHighlight);
            };
            if (first) swap.run();
            else bannerContent.animate().alpha(0f).setDuration(IOS_ANIM_MS / 2).setInterpolator(IOS_EASE_IN_OUT).withEndAction(() -> {
                swap.run();
                bannerContent.animate().alpha(1f).setDuration(IOS_ANIM_MS / 2).setInterpolator(IOS_EASE_IN_OUT).start();
            }).start();
        }
        distance.setText(formatDistance(metersLeft));
        if (step == 3 && !incidentShown) { incidentShown = true; showIncident(); }   // demo: one incident alert per run
        if (s.arrow.equals("reroute")) { if (spokenStep != step) { spokenStep = step; speak("Rerouting"); } }
        else if (spokenStep != step) { spokenStep = step; spokeNear = false; speak(formatDistance(metersLeft).replace("ft", "feet").replace("mi", "miles") + ", " + instruction(s.arrow, s.road)); }
        else if (!spokeNear && metersLeft < 60) { spokeNear = true; speak(instruction(s.arrow, s.road)); }
        long eta = System.currentTimeMillis() + tripSeconds * 1000L;
        etaArrival.setText(android.text.format.DateFormat.format("H:mm", eta));
        etaLeft.setText(String.valueOf(Math.max(1, tripSeconds / 60)));
        etaDistance.setText(String.format(java.util.Locale.US, "%.1f", tripMeters / 1609.344f));
    }

    private String formatDistance(float meters) {
        String u = prefs.getString(KEY_DISTANCE_UNITS, "FromLocale");
        boolean metric = u.equals("Metric") || (u.equals("FromLocale")
                && !java.util.Locale.getDefault().getCountry().matches("US|LR|MM|GB"));
        if (metric) return meters < 1000 ? Math.max(10, Math.round(meters / 10f) * 10) + " m"
                : String.format(java.util.Locale.US, "%.1f km", meters / 1000f);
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
