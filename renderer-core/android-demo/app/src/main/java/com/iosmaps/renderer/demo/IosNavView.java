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
import android.view.GestureDetector;
import android.view.MotionEvent;
import android.transition.ChangeBounds;
import android.transition.TransitionManager;
import android.view.animation.PathInterpolator;

/**
 * IosNavView — "iOS turn-by-turn" screen: a full-screen overlay drawn over the native map, opened with the
 * "Real Nav" or "Sim Nav" button in MapActivity's bottom row, closed with "End Route" in its tray.
 *
 * What it shows (iOS 26 Maps navigation look; values from REA reverse slice of Maps.app 24B156 + MapKit,
 * see Codex scaffold NAV_LOOK_DATA_SLICE.md):
 *  - maneuverBanner      — rounded card at the top: big turn arrow on the left (MapKit arrow outlines,
 *                          IosNavArrows), distance line + road-name line on the right.
 *  - signGrabber         — small grey capsule at the sign's bottom; tap / pull down opens the step list, swipe
 *                          left/right previews other steps (iOS screenshot, user 2026-12-04).
 *  - roadPill            — white pill with the current road in blue, above the bottom card.
 *  - routeShield          — small blue route-number badge at the sign's top-right (US-101 step in the demo).
 *  - startPill           — dark pill "Getting directions to … avoiding tolls…" shown over the sign at start.
 *  - speedLimitSign      — white rounded sign, right column top.
 *  - floatingButtons     — round 60x60 buttons, right column (overview, audio, report), 10 pt apart.
 *  - etaTray             — bottom glass card: grabber, "To <destination>" + time left; tap it to expand and show
 *                          the destination row, "Details" (route steps) and the red "End Route" capsule.
 *  - voice               — NavVoice: Gemini voice (via the box relay) with the best phone Google voice as fallback.
 * Data: tapping "Sim Nav" asks the box relay for a REAL iOS Maps route (NavRoute, iOS Maps' own directions server)
 * from DEMO_ORIGIN (Mission St) to DEST_LL (Pier 39) and drives it at the demo speed: sign arrow/road/lanes, ETA,
 * and the spoken lines are iOS's own (per-turn lines with their start/end distance windows). Until the route arrives,
 * or if the fetch fails (no NAV_TTS_TOKEN -> HTTP 401, no network), the built-in DemoStep sequence plays instead;
 * DiagLog "iosnav route ..." says which. The DEMO has no GPS: position is simulated along the route.
 * LIVE trip (2026-12-05, startLive): long-press the map -> "Directions" starts a NavSession (GPS + NavEngine, iOS
 * tracking rules from REA); this screen then shows that trip instead of the demo: real next maneuver, distance, lanes,
 * time/distance left, "Locating" / "Getting directions…" / "Rerouting…" / "Arrived", the "Directions Not Available"
 * card with "Try Again", a "Recenter" pill after the map is moved, and Overview fits the route. Speed limit sign hidden
 * (no real limit available). Night: dark cards when the phone is in dark mode. Text follows the phone's font size
 * (clamped 0.85x..1.35x so the fixed iOS rows still fit).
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
    static final long IOS_NAV_ENTER_MS = 450;   // ModeTransitionController.transitionDuration (REA 0x10076521c)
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
    static final PathInterpolator IOS_CARD_CURVE = critCurve(Math.sqrt(1000.0 / 3.0), 0.5058237870785645);

    // ---- iOS 26 MapsDesign (SwiftUI) sign/list motion ----
    // MapsDesign ManeuverList / Maneuver transitions use Animation.spring(response: 0.5, dampingFraction: 1)
    // (decompiled MapsDesign 24B156, md-modifiers list). dampingFraction 1 = critically damped, w = 2*pi/0.5;
    // played as a fixed timing curve until 99.9 % (w t = 9.23 -> 0.735 s). No physics animation.
    static final long MD_SIGN_MS = 735;
    static final PathInterpolator MD_SIGN_CURVE = critCurve(2 * Math.PI / 0.5, 0.735);
    // NavigationTray.Metrics value changes: Animation.easeInOut(duration: 0.33) (UIKit/SwiftUI ease-in-out curve).
    static final long MD_METRIC_MS = 330;

    // MapsDesign geometry (VERIFIED from decompiled SwiftUI bodies, see NAV_LOOK_DATA_SLICE "MapsDesign nav values").
    static final float MD_SIGN_RADIUS = 38f;          // Maneuver / SecondaryManeuver / JunctionView rounded rect radius
    static final float MD_SIGN_PAD_H = 24f, MD_SIGN_PAD_TOP = 24f, MD_SIGN_PAD_BOTTOM = 24f, MD_SIGN_SPACING = 16f;
    static final float MD_COMPLETED_ALPHA = 0.33f;    // Maneuver opacity when isCompleted
    static final float MD_THEN_ARROW = 56f, MD_THEN_SPACING = 18f, MD_THEN_FONT = 22f, MD_THEN_ALPHA = 0.64f;
    static final float MD_THEN_PAD_H = 26f, MD_THEN_PAD_TOP = 2f, MD_THEN_PAD_BOTTOM = 6f;
    static final float MD_LIST_SPACING = 8f;          // ManeuverList VStack spacing
    static final float MD_TRAY_PAD_H = 16f;   // NavigationTray.Metrics horizontal padding
    // STAND-IN: Liquid Glass (SwiftUI glassEffect) has no Android equivalent; a translucent white fill stands in.
    private static final int GLASS_STANDIN = 0xE6FFFFFF;
    // SwiftUI HierarchicalShapeStyle.quinary on light background: STAND-IN approximation (label at ~5 %).
    private static final int QUINARY_STANDIN = 0x0D000000;
    // Dark sign tint over GlassBlurPass: classic shares the button alpha; iOS Glass uses the measured 70% tint.
    // Alpha/mode are read when each drawable is built; distance white, road name light grey (194,194,196).
    private static final int SIGN_GLASS = 0xFF141414;
    private static final int SIGN_TEXT = 0xFFFFFFFF;
    private static final int SIGN_ROAD_TEXT = 0xFFC2C2C4;
    private static final int SYSTEM_BLUE = 0xFF1766DF;   // road-name pill text measured from the screenshot (23,102,223)
    // Demo destination name for the tray title "To <destination>" (STAND-IN: the demo route has no real place).
    static final String DEST = "Pier 39";   // demo destination (also the place card after a demo End Route)
    // Road the demo starts on (shown in the road pill before the first turn). STAND-IN demo data.
    private static final String START_ROAD = "Mission St";

    /** Timing curve of a critically damped motion x(t) = 1 - (1 + w t) e^(-w t), normalised to end at 1 at d s. */
    private static PathInterpolator critCurve(double w, double d) {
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
    static final String KEY_IGNORE_LIVE_TRAFFIC = "NavigationDirectionsIgnoreLiveTraffic";   // DrivePreferences (REA)
    static final String KEY_DISTANCE_UNITS = "DistanceUnits";                       // FromLocale | Metric | Imperial
    static final String KEY_VOICE_LEVEL = "NavigationVoiceGuidanceLevelDriving";   // 0 all, 1 alerts only, 2 muted
    // NavAudioControlFactory titles: unmuted / alerts only / muted
    static final String[] VOICE_LEVEL_NAMES = {"All Voice Guidance", "Alerts Only", "No Voice Guidance"};
    // Voice volume — Navigation.framework 24B156 config defaults (static disassembly of each NavigationConfig
    // initializer): SpokenGuidanceVolumeSoft 0.3, VolumeNormal 1.0, VolumeLoud 2.0, VolumeUserChoice default 1
    // (Normal); MNSpeechResourceController _volumeFromUserPreference maps choice 0/1/2 -> Soft/Normal/Loud
    // (anything else -> Normal) and passes it to SiriTTSSpeechRequest setPlaybackVolume.
    // Android TTS KEY_PARAM_VOLUME is 0..1, so Loud (2.0) is capped at 1.0 here: Loud and Normal sound the same.
    static final String KEY_VOICE_VOLUME = "SpokenGuidanceVolumeUserChoice";
    // Row labels from iOS 24B156 MapsSettings.bundle Localizable.loctable (en): "Voice Volume" with
    // "Softer Volume" / "Normal Volume" / "Louder Volume".
    static final String[] VOICE_VOLUME_NAMES = {"Softer Volume", "Normal Volume", "Louder Volume"};
    static final float[] VOICE_VOLUMES = {0.3f, 1.0f, 2.0f};
    // SpokenGuidancePauseSpokenAudio default TRUE on iOS (other spoken audio pauses during a prompt).
    static final String KEY_PAUSE_SPOKEN_AUDIO = "SpokenGuidancePauseSpokenAudio";
    // Our own setting (not an iOS key): which voice speaks — a Gemini voice name or "Google" (NavVoice.CHOICES).
    static final String KEY_SPOKEN_VOICE = "NavSpokenVoice";
    // iOS Settings > Maps > Spoken Directions rows (MapsSettings.bundle Localizable.loctable, en):
    //  "Directions Wake Device" — "When driving or cycling, spoken directions wake the display if the device is locked."
    //    Default UNVERIFIED (not found in Navigation.framework or the shared-cache strings); On used here.
    //  "Directions on Radio" — "On cars that support it, hear spoken directions when you're listening to the radio."
    //    = NavigationConfig SpokenGuidanceUseHFP, default false (Navigation 24B156 config initializer).
    static final String KEY_WAKE_DEVICE = "SpokenDirectionsWakeDevice";
    static final String KEY_DIRECTIONS_ON_RADIO = "SpokenGuidanceUseHFP";

    // ---- UIKit light-mode system colours (UIColor documentation values) ----
    private static final int LABEL = 0xFF000000;                 // labelColor
    private static final int SECONDARY_LABEL = 0x993C3C43;       // secondaryLabelColor
    private static final int TERTIARY_FILL = 0x1F767680;         // tertiarySystemFillColor
    private static final int SYSTEM_RED = 0xFFFF3B30;            // systemRedColor
    // NavigationMaterialColor from Maps.app Assets.car (24B156, read with /tmp/navslice/tools/carcolors.py):
    // light (0.9686, 0.9686, 0.9686) = #F7F7F7, dark (0.1098, 0.1098, 0.1176) = #1C1C1E; this screen is light-only.
    private static final int MATERIAL_STANDIN = 0xFFF7F7F7;

    private final IosNavArrows arrows;
    private final float dp;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final ArrowView bannerArrow;
    private final TextView distance, road, etaArrival, etaLeft, etaDistance;
    private final LinearLayout bannerContent;   // arrow + text, cross-faded when the next maneuver comes up
    private final NavIcon audioButton;
    private final LinearLayout settingsPanel;
    private LinearLayout settingsRows;      // the setting rows inside settingsPanel's scroll area
    private View settingsScrim;             // dimmed layer behind the open sheet
    private boolean settingsOpen;
    private Object settingsBackCb;          // android.window.OnBackInvokedCallback while the sheet is open (API 33+)
    // etaTray drag state (dragTray): finger start, velocity, whether this touch became a drag, rows height at start/full.
    private float dragStartY; private android.view.VelocityTracker dragVel; private boolean trayDragging;
    private int trayStartH, trayFullH; private android.animation.ValueAnimator trayAnim;
    private final SharedPreferences prefs;
    private final NavVoice voice; private int spokenStep = -1; private boolean spokeNear;
    private int shownStep = -1;
    private LinearLayout rerouteRow;        // reroutingBanner content: spinner + "Rerouting…"
    private LinearLayout incidentCard;      // trafficIncidentCard
    private boolean incidentShown;
    private final TextView shield;            // blue route-number badge, sign top-right
    private final LaneStrip lanes;            // lane arrows inside the sign
    private final TextView startPill;         // dark "Getting directions…" pill shown at start
    private int previewStep = -1;             // step shown while the user swipes the sign; -1 = live step
    private final LinearLayout banner;          // MapsDesign Maneuver sign (dark navy, radius 38)
    private final LinearLayout thenRow;         // MapsDesign SecondaryManeuver ("Then" sign) under the main sign
    private android.animation.ValueAnimator thenHeightAnim;   // "Then" row real height open/close (sign glass + buttons follow)
    private final ArrowView thenArrow; private final TextView thenText;
    private final LinearLayout stepList;        // MapsDesign ManeuverList expanded: every route step
    private boolean listExpanded;
    private android.animation.ValueAnimator listAnim;   // step panel open/close height animation
    private final LinearLayout tray, endRow;
    private final TextView roadPill;
    // Nav entry (REA Maps 24B156 OverlayContainerViewController.applyTransitionWithProgress: 0x1005d0b64): signTop = the
    // top content (slides down from above the screen), overlayViews = speed sign + floating buttons + road pill (fade).
    private final View signTop, speedSignView, buttonColumn;
    private View categoryScrim;             // invisible layer behind the Add Stop card: a tap outside closes it
    private LinearLayout categoryList;      // searchAlongRouteList card (Add Stop)          // white pill with the current road (blue), above the bottom card
    private Runnable onEnd;
    // Steps being driven: DEMO by default, replaced by the real iOS route when NavRoute returns (realSteps != null).
    private java.util.List<DemoStep> steps = java.util.Arrays.asList(DEMO);
    private java.util.List<NavRoute.Step> realSteps;            // same index as steps when a real route plays
    private final java.util.Set<String> spokenLines = new java.util.HashSet<>();   // "step:line" already spoken
    private int routeGen;                                         // ignores a fetch that returns after stop/restart
    // Demo trip ends (STAND-IN places): Mission St at 5th St -> Pier 39, San Francisco.
    static final double[] DEMO_ORIGIN = {37.7826, -122.4070}, DEST_LL = {37.8087, -122.4098};
    private int step; private float metersLeft; private long tripSeconds = 23 * 60; private float tripMeters = 12_400;
    private boolean running;
    // ---- LIVE trip (NavSession) ----
    private NavSession session; private NavMapOverlay overlay; private int shownRouteVersion = -1;
    private final NavSession.Listener sessionListener = this::onSession;
    private boolean live;                       // a real trip drives the screen (the demo clock is off)
    private String laneKey;                     // lane set on the sign right now (live; null = unknown -> always redraw)
    private NativeMapView glassMap;            // map whose renderer blurs the area under the round buttons
    private float[] glassSent = new float[0];
    private final int[] glassLoc = new int[2], glassMapLoc = new int[2];
    private CompassView compass;
    // Steps mode (iOS 'Steps' trip, rc1 simrc-0033..0055): browse the route maneuver by maneuver, no live guidance —
    // black sign with page dots, swipe = next / previous step and the map moves there, tray 'To <dest>' + route time,
    // expanded tray = destination / Details / End Route. Details opens the route Details sheet (sim1 dark-08).
    private boolean stepsMode; private int stepsIdx; private int stepsFramedVersion = -1;
    private LinearLayout stepsDots, stepsHeader, actGroupRef, detailsGroup, detailsSheet, detailsRows;
    private TextView stepsTitle, stepsTime;
    private View detailsScrim;
    private static final int STEPS_SIGN = 0xFF141414;   // Steps-mode sign: opaque near-black (rc1 simrc-0037 pixels ~#141414)               // round compass (iOS 'CompassView'), shown while the map is not following
    private View recenterPill;                  // round 'Recenter' button (iOS RecenterButton), shown after the map was moved
    private LinearLayout failCard;              // white card "Directions Not Available" + reason + "Try Again"
    private TextView failTitle, failText;
    // ---- screens matched to the iOS 26.1 Simulator capture (run 47536093234, screenshots simrc-NNNN + a11y frames in pt) ----
    private NavIcon overviewButton;             // iOS 'OverviewButton': route glyph <-> 'Turn-by-Turn Mode' glyph
    private boolean overviewMode;
    private LinearLayout voiceSheet;            // iOS 'Voice Controls' card
    private View voiceScrim;
    private boolean voiceOpen;
    private Object voiceBackCb;                 // OnBackInvokedCallback while the Voice Controls card is open (API 33+)
    private NavIcon mapButton;
    private MapCard mapSheet;
    private View mapScrim, map3DRow, mapGlassRow;
    private boolean appliedIosGlassLook;
    private boolean mapOpen;
    private Object mapBackCb;
    private final java.util.List<FrameLayout> mapSegs = new java.util.ArrayList<>();
    private final java.util.List<TextView> mapSegLabels = new java.util.ArrayList<>();
    private final java.util.List<View> voiceSegs = new java.util.ArrayList<>();
    private final java.util.List<TextView> voiceSegLabels = new java.util.ArrayList<>();
    private final java.util.List<View[]> volumeRows = new java.util.ArrayList<>();   // {round icon, check mark}
    private TextView trayDestName;              // destination row of the expanded tray
    private LinearLayout trayMetrics, arrivalBox; private TextView arrivalTitle, arrivalSub; private View trayGrabber;
    private boolean arrivedShown;
    private View mapDim, trayHeader;            // mapDim: black layer under all nav views (map dims behind tray / Voice Controls)
    private NavRoute.SignEvent activeSign;      // iOS sign text shown now (live trips), null = the step's own text
    private String signKey;
    private boolean metricsBlank;               // rerouting: arrival / min / mi values are blank grey bars
    private NavSession.Phase lastPhase;        // phase changes must restore the Then row even on the same step
    private int demoLaneStep = -1; private boolean demoLanesShown;
    private int navBottomInset, navButtonInset; private boolean trayInsetLogged;
    private LinearLayout rerouteNext; private ArrowView rerouteNextArrow; private TextView rerouteNextText;
    private View signGrabberView; private LinearLayout listPanel;
    static final float MIN_FONT_SCALE = 0.85f, MAX_FONT_SCALE = 1.35f;   // OUR clamp: iOS rows have fixed heights

    IosNavView(Context ctx) {
        super(ctx);
        dp = ctx.getResources().getDisplayMetrics().density;   // 1 iOS pt == 1 Android dp
        arrows = new IosNavArrows(ctx.getAssets());
        setClickable(false);   // map underneath keeps receiving pans/zooms
        prefs = ctx.getSharedPreferences("ios-nav-settings", Context.MODE_PRIVATE);
        // ---------------- voice: NavVoice (Gemini via the box relay, best phone Google voice as fallback) ----------------
        voice = new NavVoice(ctx, NAV_SPEECH);

        // ---------------- maneuverSign: iOS 26 MapsDesign Maneuver sign at the top of the ManeuverList ----------------
        // Glass card, rounded-rect radius 38 (bottom radius 0 when the "Then" sign is attached below), content
        // padding 24 / 24 / 24, arrow-to-text spacing 16, lane guidance inside with padding 20 / 20 / 16.
        LinearLayout signStack = new LinearLayout(ctx);
        signStack.setOrientation(LinearLayout.VERTICAL);
        signTop = signStack;
        banner = new LinearLayout(ctx);
        banner.setOrientation(LinearLayout.VERTICAL);
        banner.setBackground(round(signGlass(), MD_SIGN_RADIUS, MD_SIGN_RADIUS, MD_SIGN_RADIUS, MD_SIGN_RADIUS));
        banner.setElevation(6 * dp);
        banner.setPadding(px(MD_SIGN_PAD_H), px(MD_SIGN_PAD_TOP), px(MD_SIGN_PAD_H), px(MD_SIGN_PAD_BOTTOM));
        bannerContent = new LinearLayout(ctx);
        bannerContent.setOrientation(LinearLayout.HORIZONTAL);
        banner.addView(bannerContent, new LinearLayout.LayoutParams(-1, -2));
        // Arrow box 48 x 58 at reference 58 (NavManeverSignLayoutBase; MapsDesign arrow image size not read yet).
        bannerArrow = new ArrowView(ctx, 58f, SIGN_TEXT);
        bannerContent.addView(bannerArrow, new LinearLayout.LayoutParams(px(48), px(58)));
        LinearLayout text = new LinearLayout(ctx);
        text.setOrientation(LinearLayout.VERTICAL);
        // distanceLine / roadNameLine: Maps builds these attributed strings (fonts 27 Heavy / 24 Medium from the
        // NavManeverSignLayoutBase path; the MapsDesign attributed fonts are not read yet).
        distance = label(ctx, 28, Typeface.create("sans-serif", Typeface.BOLD), SIGN_TEXT);   // screenshot: ~20 pt cap height
        road = label(ctx, 28, Typeface.create("sans-serif-medium", Typeface.NORMAL), SIGN_ROAD_TEXT);   // screenshot: ~24 pt glyph height
        road.setMaxLines(2);
        text.addView(distance);
        text.addView(road);
        LinearLayout.LayoutParams textLp = new LinearLayout.LayoutParams(0, -2, 1f);
        textLp.gravity = Gravity.CENTER_VERTICAL;
        textLp.leftMargin = px(MD_SIGN_SPACING);
        bannerContent.addView(text, textLp);
        // routeShield — small blue rounded badge with a white route number at the sign's top-right (iOS shows the
        // road's shield there, e.g. the I-90 shield in the video). STAND-IN artwork: iOS draws VectorKit shields.
        shield = label(ctx, 15, Typeface.create("sans-serif", Typeface.BOLD), SIGN_TEXT);
        shield.setGravity(Gravity.CENTER);
        GradientDrawable sh = round(0xFF1E5BC6, 8, 8, 8, 8);
        sh.setStroke(px(2), SIGN_TEXT);
        shield.setBackground(sh);
        shield.setPadding(px(7), px(3), px(7), px(3));
        shield.setVisibility(GONE);
        LinearLayout.LayoutParams shLp = new LinearLayout.LayoutParams(-2, -2);
        shLp.gravity = Gravity.TOP;
        bannerContent.addView(shield, shLp);
        // reroutingBanner — replaces arrow + text while a new route is fetched (NavManeuverReroutingView):
        // 30x30 activity spinner, 16 pt gap, "Rerouting…" system 30 pt (weight STAND-IN medium), shrinks to 70% to fit.
        rerouteRow = new LinearLayout(ctx);
        rerouteRow.setOrientation(LinearLayout.HORIZONTAL);
        rerouteRow.setGravity(Gravity.CENTER_VERTICAL);
        android.widget.ProgressBar spin = new android.widget.ProgressBar(ctx);
        rerouteRow.addView(spin, new LinearLayout.LayoutParams(px(30), px(30)));
        TextView rr = label(ctx, 30, Typeface.create("sans-serif-medium", Typeface.NORMAL), SIGN_TEXT);
        rr.setText("Rerouting…");
        rr.setAutoSizeTextTypeUniformWithConfiguration(21, 30, 1, TypedValue.COMPLEX_UNIT_DIP);   // min scale 0.7
        rr.setMaxLines(1);
        LinearLayout.LayoutParams rrLp = new LinearLayout.LayoutParams(0, -2, 1f);
        rrLp.leftMargin = px(16);
        rerouteRow.addView(rr, rrLp);
        rerouteRow.setVisibility(GONE);
        banner.addView(rerouteRow, new LinearLayout.LayoutParams(-1, px(58)));
        // rerouteNext — under 'Rerouting…' iOS keeps the old next maneuver in a lighter full-width band: arrow + short
        // instruction in grey ('Turn left', simrc-0042). Arrow column and text start line up with the normal sign.
        // STAND-IN: band tint, text size and the band height (~53 pt) measured by eye from the screenshot.
        rerouteNext = new LinearLayout(ctx);
        rerouteNext.setOrientation(LinearLayout.HORIZONTAL);
        rerouteNext.setGravity(Gravity.CENTER_VERTICAL);
        rerouteNext.setBackgroundColor(0x14FFFFFF);
        rerouteNext.setPadding(px(MD_SIGN_PAD_H), 0, px(MD_SIGN_PAD_H), 0);
        rerouteNextArrow = new ArrowView(ctx, 40f, 0xFFB4B4B8);
        rerouteNext.addView(rerouteNextArrow, new LinearLayout.LayoutParams(px(48), px(40)));
        rerouteNextText = label(ctx, 24, Typeface.create("sans-serif-medium", Typeface.NORMAL), 0xFFB4B4B8);
        rerouteNextText.setMaxLines(1);
        LinearLayout.LayoutParams rnLp = new LinearLayout.LayoutParams(0, -2, 1f);
        rnLp.leftMargin = px(MD_SIGN_SPACING);
        rerouteNext.addView(rerouteNextText, rnLp);
        rerouteNext.setVisibility(GONE);
        LinearLayout.LayoutParams rnBandLp = new LinearLayout.LayoutParams(-1, px(53));
        rnBandLp.leftMargin = -px(MD_SIGN_PAD_H); rnBandLp.rightMargin = -px(MD_SIGN_PAD_H); rnBandLp.topMargin = px(14);
        banner.addView(rerouteNext, rnBandLp);
        // signGrabber — small grey capsule (36 x 5) centred at the bottom of the sign, as in the iOS screenshot; pulling the
        // sign down (or tapping it) opens the step list. Swiping left/right still previews other steps for 5 s.
        // laneGuidance — row of lane arrows inside the sign (REA: NavSignLaneGuidanceView lane width 60 pt, 51 when
        // scale <= 2, height <= 25, edge fade alpha 0->1 over the outer halves of the first/last lane); lanes you need
        // are white, the others dimmed. Hidden when the step has no lane data.
        lanes = new LaneStrip(ctx);
        LinearLayout.LayoutParams laneLp = new LinearLayout.LayoutParams(-2, px(25 + 16));
        laneLp.gravity = Gravity.CENTER_HORIZONTAL;
        laneLp.topMargin = px(16);
        banner.addView(lanes, laneLp);
        // stepsDots — page dots under the Steps-mode sign (rc1 simrc-0037: one per step, 8 pt, current white, others grey).
        stepsDots = new LinearLayout(ctx);
        stepsDots.setOrientation(LinearLayout.HORIZONTAL);
        stepsDots.setGravity(Gravity.CENTER);
        stepsDots.setVisibility(GONE);
        LinearLayout.LayoutParams dotsLp = new LinearLayout.LayoutParams(-1, px(16));
        dotsLp.topMargin = px(14);
        banner.addView(stepsDots, dotsLp);
        View signGrabber = new View(ctx);
        signGrabber.setBackground(round(0xFF828386, 2.5f, 2.5f, 2.5f, 2.5f));
        LinearLayout.LayoutParams sgLp = new LinearLayout.LayoutParams(px(36), px(5));
        sgLp.gravity = Gravity.CENTER_HORIZONTAL;
        sgLp.topMargin = px(14);
        banner.addView(signGrabber, sgLp);
        signGrabberView = signGrabber;
        banner.setPadding(px(MD_SIGN_PAD_H), px(MD_SIGN_PAD_TOP), px(MD_SIGN_PAD_H), px(10));
        GestureDetector swipe = new GestureDetector(ctx, new GestureDetector.SimpleOnGestureListener() {
            @Override public boolean onDown(MotionEvent e) { return true; }
            @Override public boolean onSingleTapUp(MotionEvent e) { toggleStepList(); return true; }
            @Override public boolean onFling(MotionEvent a, MotionEvent b, float vx, float vy) {
                if (Math.abs(vx) < Math.abs(vy)) { if ((vy > 0) != listExpanded) toggleStepList(); return true; }   // down opens, up folds
                if (stepsMode) { stepsGo(stepsIdx + (vx < 0 ? 1 : -1)); return true; }   // Steps: swipe = next / previous step
                int from = previewStep >= 0 ? previewStep : step;
                previewSign(Math.max(0, Math.min(steps.size() - 1, from + (vx < 0 ? 1 : -1))));
                return true;
            }
        });
        banner.setOnTouchListener((v, e) -> swipe.onTouchEvent(e));
        signStack.addView(banner, new LinearLayout.LayoutParams(-1, -2));
        // thenSign — MapsDesign SecondaryManeuver: HStack spacing 18, arrow 56 x 56, text system 22 pt in
        // primary at 64 % opacity, padding h 26 / top 2 / bottom 6, quinary background, bottom radius 38.
        // Appears/disappears with scale + blur(10) (blur STAND-IN: scale + fade only on Android).
        thenRow = new LinearLayout(ctx);
        thenRow.setOrientation(LinearLayout.HORIZONTAL);
        thenRow.setGravity(Gravity.CENTER_VERTICAL);
        thenRow.setPadding(px(MD_THEN_PAD_H), px(MD_THEN_PAD_TOP), px(MD_THEN_PAD_H), px(MD_THEN_PAD_BOTTOM));
        thenRow.setBackground(thenBackground(true));   // quinary on dark; bottom square while the step list is open
        thenRow.setElevation(6 * dp);
        thenArrow = new ArrowView(ctx, MD_THEN_ARROW, SIGN_TEXT);
        thenArrow.setAlpha(MD_THEN_ALPHA);
        thenRow.addView(thenArrow, new LinearLayout.LayoutParams(px(MD_THEN_ARROW), px(MD_THEN_ARROW)));
        thenText = label(ctx, MD_THEN_FONT, Typeface.create("sans-serif-medium", Typeface.NORMAL), applyAlpha(SIGN_TEXT, MD_THEN_ALPHA));   // REA MapsDesign 0x216db55d4: systemFont(22, UIFontWeightMedium 0.23)
        thenText.setText("Then");
        LinearLayout.LayoutParams thenLp = new LinearLayout.LayoutParams(0, -2, 1f);
        thenLp.leftMargin = px(MD_THEN_SPACING);
        thenRow.addView(thenText, thenLp);
        thenRow.setVisibility(GONE);
        signStack.addView(thenRow, new LinearLayout.LayoutParams(-1, -2));
        // stepList — MapsDesign ManeuverList expanded (tap the sign): ScrollView, VStack spacing 8, one rounded
        // sign per step; completed steps at 0.33 opacity. Expand/collapse with the 0.5 s critically damped curve.
        android.widget.ScrollView listScroll = new android.widget.ScrollView(ctx);
        stepList = new LinearLayout(ctx);
        stepList.setOrientation(LinearLayout.VERTICAL);
        listScroll.addView(stepList);
        // listPanel — expanded step list (sign pulled down, simrc-0048): the sign grows to almost the full screen (its bottom
        // edge 51 pt above the screen bottom) with a grey up-chevron at the bottom that folds it back (tap or swipe up);
        // the sign's grabber hides while it is open. Height is set in toggleStepList from the real screen size.
        listPanel = new LinearLayout(ctx);
        listPanel.setOrientation(LinearLayout.VERTICAL);
        listPanel.setBackground(round(signGlass(), 0, 0, MD_SIGN_RADIUS, MD_SIGN_RADIUS));
        listPanel.setElevation(6 * dp);
        listPanel.setPadding(px(MD_SIGN_PAD_H), 0, px(MD_SIGN_PAD_H), 0);
        listPanel.addView(listScroll, new LinearLayout.LayoutParams(-1, 0, 1f));
        View chevron = new View(ctx) {
            private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            @Override protected void onDraw(Canvas c) {
                p.setColor(0xFF828386); p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(4 * dp); p.setStrokeCap(Paint.Cap.ROUND);
                float w = getWidth(), h = getHeight(), cw = 26 * dp, ch = 5 * dp;   // chevron 52 x 10 pt (by eye, simrc-0048)
                Path v = new Path(); v.moveTo(w / 2 - cw, h / 2 + ch); v.lineTo(w / 2, h / 2 - ch); v.lineTo(w / 2 + cw, h / 2 + ch);
                c.drawPath(v, p);
            }
        };
        chevron.setContentDescription("Collapse route steps");
        chevron.setOnClickListener(v -> { if (listExpanded) toggleStepList(); });
        listPanel.addView(chevron, new LinearLayout.LayoutParams(-1, px(62)));
        listPanel.setVisibility(GONE);
        signStack.addView(listPanel, new LinearLayout.LayoutParams(-1, px(360)));
        FrameLayout.LayoutParams stackLp = new FrameLayout.LayoutParams(-1, -2, Gravity.TOP);
        stackLp.setMargins(px(8), px(8), px(8), 0);   // STAND-IN: sign container insets not extracted
        addView(signStack, stackLp);
        // startPill — dark rounded pill over the top of the sign: "Getting directions to <dest> [avoiding tolls]…",
        // fades out after 2.5 s (iOS 26 video frame, user 2026-12-04; size/timing STAND-IN).
        startPill = label(ctx, 15, Typeface.create("sans-serif-medium", Typeface.NORMAL), SIGN_TEXT);
        startPill.setGravity(Gravity.CENTER);
        startPill.setBackground(round(0xF0060A12, 20, 20, 20, 20));
        startPill.setPadding(px(16), px(8), px(16), px(8));
        startPill.setElevation(8 * dp);
        startPill.setVisibility(GONE);
        FrameLayout.LayoutParams pillLp = new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        pillLp.topMargin = px(2);
        addView(startPill, pillLp);

        // ---------------- speedLimitSign (left) + floatingButtons (right), as in the iOS screenshot ----------------
        // speedLimitSign — white rounded US sign "SPEED LIMIT 35", left edge under the turn card (screenshot: ~54 x 61 pt,
        // 19 pt from the left). floatingButtons — three white round buttons with black glyphs on the right: route overview,
        // audio (speaker + alert), report (speech bubble "!"). Sizes from REA (NavIndicatorsViewController): 60 x 60,
        // stack spacing 10, corner radius 30, glyph 28 pt, tint labelColor, shadow radius 1; recenter padding 16.
        // Long-press the audio button to open the settings panel (iOS opens settings from the audio card; STAND-IN).
        // STAND-IN glyphs: SF Symbols are not on Android.
        FrameLayout.LayoutParams spLp = new FrameLayout.LayoutParams(px(54), px(64), Gravity.TOP | Gravity.START);
        spLp.setMargins(px(16), px(8 + 24 + 58 + 14 + 5 + 10 + 12), 0, 0);
        addView(new SpeedSign(ctx, 35), spLp);
        LinearLayout column = new LinearLayout(ctx);
        column.setOrientation(LinearLayout.VERTICAL);
        column.setGravity(Gravity.CENTER_HORIZONTAL);
        // Visual: Map is the third glass circle, below Audio; column visibility/alpha owns all three together.
        String[][] buttons = {{"route", "Overview Mode"}, {"audio0", "Audio Control"}, {"layers", "Map"}};
        NavIcon audio = null;
        for (String[] b : buttons) {
            NavIcon btn = new NavIcon(ctx, b[0]);
            btn.setContentDescription(b[1]);
            btn.setBackground(glassButton());
            btn.setElevation(glassShadow());
            btn.setOnClickListener(v -> {
                if (b[1].equals("Map")) { toggleMapSheet(); return; }
                DiagLog.log("iosnav button " + b[1]);
                if (b[1].equals("Audio Control")) toggleVoiceSheet();   // iOS: opens the Voice Controls card (simrc-0030/0070)
                else toggleOverview();                                  // Overview Mode <-> Turn-by-Turn Mode (simrc-0024/0027)
            });
            if (b[1].equals("Audio Control")) btn.setOnLongClickListener(v -> { toggleSettings(); return true; });
            if (b[1].equals("Audio Control")) audio = btn;
            else if (b[1].equals("Map")) mapButton = btn;
            else overviewButton = btn;
            float size = b[1].equals("Map") ? mapTune("NAV_MAP_BUTTON_SIZE_PT", 60) : 60;
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(px(size), px(size));
            lp.topMargin = px(b[1].equals("Map") ? mapTune("NAV_MAP_BUTTON_GAP_PT", 10) : 10);
            column.addView(btn, lp);
        }
        audioButton = audio;
        FrameLayout.LayoutParams colLp = new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.END);
        colLp.setMargins(0, px(8 + 24 + 58 + 14 + 5 + 10), px(16), 0);
        addView(column, colLp);
        // Follow the sign's real bottom edge: the sign grows when lanes or the "Then" row show, so the speed sign and the
        // buttons are placed 12 / 10 pt below wherever it ends (fixed offsets overlapped it on the phone, user 2026-12-04).
        View speedView = getChildAt(getChildCount() - 2);
        speedSignView = speedView; buttonColumn = column;
        signStack.addOnLayoutChangeListener((v, l, t, r, bt, ol, ot, or, ob) -> {
            // While the step list is open the sign reaches almost the screen bottom; the speed sign and buttons are hidden
            // then and must keep their collapsed place (following the open list pushed them off screen, phone 2026-12-05).
            if (bt == ob || listExpanded) return;
            FrameLayout.LayoutParams a = (FrameLayout.LayoutParams) speedView.getLayoutParams();
            FrameLayout.LayoutParams c = (FrameLayout.LayoutParams) column.getLayoutParams();
            a.topMargin = bt + px(12); c.topMargin = bt + px(10 - 10);
            speedView.setLayoutParams(a); column.setLayoutParams(c);
            if (compass != null) { FrameLayout.LayoutParams k = (FrameLayout.LayoutParams) compass.getLayoutParams(); k.topMargin = bt + px(12); compass.setLayoutParams(k); }
        });

        // ---------------- etaTray: bottom glass pill (iOS screenshot, user 2026-12-04) ----------------
        // Collapsed: small grey grabber bar on top, then three equal columns: arrival time / minutes left / miles left
        // (value ~24 pt semibold black over a ~17 pt grey title), inset 17 pt from the sides; bottom follows system insets.
        // Tap: expands with the CardAnimation default curve to show a destination row (orange round icon, name,
        // round phone button), a "Details" row (list icon; opens the route steps) and the red "End Route" capsule.
        // STAND-IN: card radius/inset, row sizes and colours measured by eye from the video (not read from Maps);
        // The white tint is 55% over GlassBlurPass's blurred map; updateBottomLayout owns the lower placement.
        tray = new LinearLayout(ctx);
        tray.setOrientation(LinearLayout.VERTICAL);
        // Corner radius: REA Maps NavTrayViewController updateCardCornerRadiusForLayout (0x10011c274) = headerHeight * 0.5
        // for the collapsed phone card -> 80 pt metrics row * 0.5 = 40.
        tray.setBackground(round(trayGlass(), 40, 40, 40, 40));
        tray.setElevation(8 * dp);
        tray.setPadding(0, px(6), 0, px(6));   // metrics row carries its own 16 pt padding (was 20/18 by eye)
        LinearLayout header = new LinearLayout(ctx);
        trayHeader = header;
        header.setOrientation(LinearLayout.VERTICAL);
        View grabber = new View(ctx);   // trayGrabber — 36 x 5 grey capsule centred at the top
        trayGrabber = grabber;
        grabber.setBackground(round(0x4D3C3C43, 2.5f, 2.5f, 2.5f, 2.5f));
        LinearLayout.LayoutParams gLp = new LinearLayout.LayoutParams(px(36), px(5));
        gLp.gravity = Gravity.CENTER_HORIZONTAL;
        gLp.bottomMargin = px(10);
        header.addView(grabber, gLp);
        LinearLayout metrics = new LinearLayout(ctx);
        metrics.setOrientation(LinearLayout.HORIZONTAL);
        metrics.setGravity(Gravity.CENTER_VERTICAL);
        etaArrival = trayValue(ctx, metrics, "arrival");
        etaLeft = trayValue(ctx, metrics, "min");
        etaDistance = trayValue(ctx, metrics, "mi");
        metrics.setPadding(px(MD_TRAY_PAD_H), 0, px(MD_TRAY_PAD_H), 0);   // NavigationTray.Metrics horizontal padding 16
        header.addView(metrics, new LinearLayout.LayoutParams(-1, px(80)));   // NavigationTray.Metrics frame height 80
        trayMetrics = metrics;
        // stepsHeader — Steps-mode tray title (rc1 simrc-0033 'TopLabel' / 'BottomLabel'): 'To <destination>' bold, route
        // time grey under it, left-aligned (x 29.5 pt), replacing the arrival / min / mi row.
        stepsHeader = new LinearLayout(ctx);
        stepsHeader.setOrientation(LinearLayout.VERTICAL);
        stepsHeader.setPadding(px(12.5f), 0, px(16), px(12));
        stepsTitle = label(ctx, 26, Typeface.DEFAULT_BOLD, LABEL);
        stepsTime = label(ctx, 22, Typeface.DEFAULT, SECONDARY_LABEL);
        stepsHeader.addView(stepsTitle); stepsHeader.addView(stepsTime);
        stepsHeader.setVisibility(GONE);
        header.addView(stepsHeader, new LinearLayout.LayoutParams(-1, -2));
        // arrivalBox — tray at arrival (simrc-0096): bold title + grey '<distance> to <destination>' centred, End Route right
        // under it (no expanding), and the sign / buttons / speed sign / road pill gone. iOS titled it 'Parking' because the
        // drive ended at a parking lot; we have no parking data, so the title is 'Arrived' (STAND-IN title rule).
        arrivalBox = new LinearLayout(ctx);
        arrivalBox.setOrientation(LinearLayout.VERTICAL);
        arrivalBox.setGravity(Gravity.CENTER_HORIZONTAL);
        arrivalBox.setPadding(0, px(16), 0, px(4));
        arrivalTitle = label(ctx, 26, Typeface.DEFAULT_BOLD, LABEL);
        arrivalSub = label(ctx, 20, Typeface.DEFAULT, SECONDARY_LABEL);
        arrivalBox.addView(arrivalTitle); arrivalBox.addView(arrivalSub);
        arrivalBox.setVisibility(GONE);
        header.addView(arrivalBox, new LinearLayout.LayoutParams(-1, -2));
        tray.addView(header, new LinearLayout.LayoutParams(-1, -2));
        endRow = new LinearLayout(ctx);
        endRow.setOrientation(LinearLayout.VERTICAL);
        // trayRows — expanded nav tray as in the iOS 26.1 Simulator (simrc-0042 + a11y 'NavigationCell' frames): rows start
        // 23.4 pt from the screen edge (tray margin 17 + 6.4) and are 65.3 pt tall; a destination row in its own rounded
        // group, then one group with 'Add Stop' (blue +) and 'Voice Controls' (grey speaker) split by an inset hairline;
        // groups 10.6 pt apart, End Route 19.6 pt below. STAND-IN: group fill and radius by eye; destination icon is a
        // generic star (iOS shows the place's category artwork, not available here).
        endRow.setPadding(px(6.4f), px(6), px(6.4f), px(10));
        LinearLayout destGroup = trayGroup(ctx);
        TextView destIcon = label(ctx, 20, Typeface.DEFAULT_BOLD, 0xFFFFFFFF);
        destIcon.setText("★"); destIcon.setGravity(Gravity.CENTER);
        destIcon.setBackground(round(0xFF6E6FD8, 19, 19, 19, 19));
        trayDestName = trayRow(ctx, destGroup, destIcon, DEST, () -> DiagLog.log("iosnav tray destination row"));
        endRow.addView(destGroup, new LinearLayout.LayoutParams(-1, -2));
        // detailsRow — Steps mode only (rc1 simrc-0037 'NavigationCell' Details, list symbol): opens the Details sheet.
        detailsGroup = trayGroup(ctx);
        NavIcon listIcon = new NavIcon(ctx, "list");
        listIcon.setInk(0xFF8E8E93);
        trayRow(ctx, detailsGroup, listIcon, "Details", this::openDetails);
        LinearLayout.LayoutParams dgLp = new LinearLayout.LayoutParams(-1, -2);
        dgLp.topMargin = px(10.6f);
        detailsGroup.setVisibility(GONE);
        endRow.addView(detailsGroup, dgLp);
        LinearLayout actGroup = trayGroup(ctx);
        actGroupRef = actGroup;
        TextView plus = label(ctx, 34, Typeface.create("sans-serif-light", Typeface.NORMAL), 0xFF007AFF);
        plus.setText("+"); plus.setGravity(Gravity.CENTER);
        trayRow(ctx, actGroup, plus, "Add Stop", () -> showCategories(categoryList.getVisibility() != VISIBLE, "row"));
        View hair = new View(ctx);
        hair.setBackgroundColor(0x26000000);
        LinearLayout.LayoutParams hairLp = new LinearLayout.LayoutParams(-1, Math.max(1, Math.round(0.5f * dp)));
        hairLp.leftMargin = px(64.3f); hairLp.rightMargin = px(15);
        actGroup.addView(hair, hairLp);
        NavIcon spk = new NavIcon(ctx, "audio0");
        spk.setInk(0xFF8E8E93);
        trayRow(ctx, actGroup, spk, "Voice Controls", this::openVoiceSheet);
        LinearLayout.LayoutParams agLp = new LinearLayout.LayoutParams(-1, -2);
        agLp.topMargin = px(10.6f);
        endRow.addView(actGroup, agLp);
        // endRouteButton — full-width red capsule "End Route" (white bold), systemRed; REA NavTrayMetrics endButtonHeight 60,
        // Title2 Bold, top padding 20.
        TextView end = label(ctx, 22, Typeface.create("sans-serif", Typeface.BOLD), 0xFFFFFFFF);
        end.setText("End Route");
        end.setGravity(Gravity.CENTER);
        end.setBackground(round(SYSTEM_RED, 30, 30, 30, 30));
        end.setOnClickListener(v -> { DiagLog.log("iosnav end tapped"); if (onEnd != null) onEnd.run(); });
        LinearLayout.LayoutParams endLp = new LinearLayout.LayoutParams(-1, px(60));
        endLp.topMargin = px(19.6f);
        endRow.addView(end, endLp);
        endRow.setVisibility(GONE);
        tray.addView(endRow);
        header.setOnClickListener(v -> {
            if (arrivedShown) return;   // arrival tray has no expanded state
            boolean open = endRow.getVisibility() != VISIBLE;
            // etaTray open/close: card height change uses the CardAnimation default curve (IOS_CARD_MS / IOS_CARD_CURVE);
            // NavTrayHeaderView -_updateLayout fades header parts between alpha 0.3 and 1 as it expands.
            // Same per-frame height animation as the drag (settleTray), NOT a ChangeBounds transition: ChangeBounds holds
            // this view's layout still until it ends, so the road pill and Recenter (placed from the tray height in
            // updateBottomLayout) froze and then jumped (user video 2026-12-07, frames 45-77).
            endRow.animate().cancel();
            trayFullH = trayRowsFullHeight();
            setTrayRowsHeight(open ? 0 : endRow.getHeight());
            endRow.setVisibility(VISIBLE);
            endRow.setAlpha(open ? 0.3f : 1f);
            if (open) endRow.animate().alpha(1f).setDuration(IOS_CARD_MS).setInterpolator(IOS_CARD_CURVE).start();
            settleTray(open);
            DiagLog.log("iosnav tray " + (open ? "expanded" : "collapsed"));
        });
        header.setOnTouchListener(this::dragTray);   // drag the grabber/ETA row up or down; a plain tap still toggles
        FrameLayout.LayoutParams trayLp = new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM);
        trayLp.setMargins(px(17), 0, px(17), px(mapTune("NAV_TRAY_BOTTOM_PT", 8)));
        addView(tray, trayLp);
        // mapDim — iOS dims the map (not the sign) behind the expanded tray and the Voice Controls card (simrc-0039 -> 0042:
        // map pixels x ~0.86; simrc-0072 -> 0073: x ~0.8). Black layer at index 0 = under every nav view; alpha follows the
        // tray's open fraction / the card's slide (updateDim). Hooks NAV_DIM_TRAY (0.14), NAV_DIM_VOICE (0.2).
        mapDim = new View(ctx);
        mapDim.setBackgroundColor(0xFF000000);
        mapDim.setAlpha(0f);
        addView(mapDim, 0, new FrameLayout.LayoutParams(-1, -1));
        // ---------------- searchAlongRouteList: stop categories card (NavCategoryListViewController) ----------------
        // Background NavigationMaterialColor (#F7F7F7, Maps Assets.car), header padding 16; rows (NavCategoryCell) >= 78 pt,
        // 54x54 round icons (corner 27), icon leading 12, icon-to-text 10, content corner 10.
        categoryList = new LinearLayout(ctx);
        categoryList.setOrientation(LinearLayout.VERTICAL);
        categoryList.setBackground(round(MATERIAL_STANDIN, 14, 14, 14, 14));
        categoryList.setElevation(10 * dp);
        categoryList.setPadding(px(16), px(16), px(16), px(16));
        categoryList.setVisibility(GONE);
        categoryList.setClickable(true);   // taps on the card itself must not reach the scrim behind it
        // Closable (user phone 2026-12-05 "Can't exit menu"): round X in a title row, back gesture, or a tap outside.
        // STAND-IN: iOS's Add Stop sheet layout is not captured yet; same close pattern as the settings sheet.
        LinearLayout catHead = new LinearLayout(ctx);
        catHead.setOrientation(LinearLayout.HORIZONTAL);
        catHead.setGravity(Gravity.CENTER_VERTICAL);
        TextView catTitle = label(ctx, 20, Typeface.DEFAULT_BOLD, LABEL);
        catTitle.setText("Add Stop");
        catHead.addView(catTitle, new LinearLayout.LayoutParams(0, -2, 1f));
        TextView catClose = label(ctx, 14, Typeface.DEFAULT_BOLD, 0xFF8E8E93);
        catClose.setText("✕");
        catClose.setGravity(Gravity.CENTER);
        catClose.setBackground(round(0xFFE5E5EA, 15, 15, 15, 15));
        catClose.setContentDescription("Close");
        catClose.setOnClickListener(v -> showCategories(false, "x"));
        catHead.addView(catClose, new LinearLayout.LayoutParams(px(30), px(30)));
        categoryList.addView(catHead, new LinearLayout.LayoutParams(-1, -2));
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
            row.setOnClickListener(v -> { DiagLog.log("iosnav category " + name); showCategories(false, "picked " + name); });
            categoryList.addView(row, new LinearLayout.LayoutParams(-1, px(78)));
        }
        FrameLayout.LayoutParams catLp = new FrameLayout.LayoutParams(-1, -2, Gravity.CENTER);
        catLp.setMargins(px(16), 0, px(16), 0);
        categoryScrim = new View(ctx);
        categoryScrim.setVisibility(GONE);
        categoryScrim.setOnClickListener(v -> showCategories(false, "outside"));
        addView(categoryScrim, new FrameLayout.LayoutParams(-1, -1));
        addView(categoryList, catLp);
        // roadPill — white rounded pill with the road you are on in bold blue (screenshot "Fisher Rd"), centred above
        // the bottom card. STAND-IN size/offset measured by eye from the screenshot.
        roadPill = label(ctx, 20, Typeface.create("sans-serif-medium", Typeface.BOLD), SYSTEM_BLUE);
        roadPill.setBackground(round(0xFFFFFFFF, 14, 14, 14, 14));
        roadPill.setPadding(px(14), px(7), px(14), px(7));
        roadPill.setElevation(4 * dp);
        FrameLayout.LayoutParams rpLp = new FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        rpLp.bottomMargin = px(20 + 100 + 30);
        addView(roadPill, rpLp);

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
        // Closable (user 2026-12-05): the round X in its title row, the back button, or a tap anywhere outside it.
        // settingsScrim — invisible full-screen layer behind the open card that catches a tap outside it to close.
        settingsScrim = new View(ctx);
        settingsScrim.setBackgroundColor(0x00000000);
        settingsScrim.setVisibility(GONE);
        settingsScrim.setOnClickListener(v -> closeSettings("scrim"));
        addView(settingsScrim, new FrameLayout.LayoutParams(-1, -1));
        settingsPanel = new LinearLayout(ctx);
        settingsPanel.setOrientation(LinearLayout.VERTICAL);
        settingsPanel.setBackground(round(0xFFFFFFFF, 14, 14, 14, 14));
        settingsPanel.setElevation(10 * dp);
        settingsPanel.setPadding(px(16), px(16), px(16), px(16));
        settingsPanel.setVisibility(GONE);
        settingsPanel.setClickable(true);   // taps on the card itself must not fall through to the scrim
        // sheetHeader — title row at the top of the card: "Voice & Settings" on the left, sheetCloseButton on the right.
        LinearLayout sheetHeader = new LinearLayout(ctx);
        sheetHeader.setOrientation(LinearLayout.VERTICAL);
        sheetHeader.setPadding(0, 0, 0, px(6));
        LinearLayout titleRow = new LinearLayout(ctx);
        titleRow.setOrientation(LinearLayout.HORIZONTAL);
        titleRow.setGravity(Gravity.CENTER_VERTICAL);
        TextView sheetTitle = label(ctx, 20, Typeface.DEFAULT_BOLD, LABEL);
        sheetTitle.setText("Voice & Settings");
        titleRow.addView(sheetTitle, new LinearLayout.LayoutParams(0, -2, 1f));
        // sheetCloseButton — 30 dp light-grey circle with a grey bold "✕"; tapping it closes the sheet.
        TextView sheetCloseButton = label(ctx, 14, Typeface.DEFAULT_BOLD, 0xFF8E8E93);
        sheetCloseButton.setText("✕");
        sheetCloseButton.setGravity(Gravity.CENTER);
        sheetCloseButton.setBackground(round(0xFFE5E5EA, 15, 15, 15, 15));
        sheetCloseButton.setContentDescription("Close settings");
        sheetCloseButton.setOnClickListener(v -> closeSettings("x"));
        titleRow.addView(sheetCloseButton, new LinearLayout.LayoutParams(px(30), px(30)));
        sheetHeader.addView(titleRow);
        settingsPanel.addView(sheetHeader);
        // settingsScroll — holds the setting rows; capped at 60% of the screen height and scrolls past that.
        android.widget.ScrollView settingsScroll = new android.widget.ScrollView(ctx) {
            @Override protected void onMeasure(int w, int h) {
                int max = (int) (getResources().getDisplayMetrics().heightPixels * 0.6f);
                super.onMeasure(w, MeasureSpec.makeMeasureSpec(max, MeasureSpec.AT_MOST));
            }
        };
        settingsRows = new LinearLayout(ctx);
        settingsRows.setOrientation(LinearLayout.VERTICAL);
        settingsScroll.addView(settingsRows);
        settingsPanel.addView(settingsScroll);
        addSettingRow(ctx, "Avoid Tolls", () -> prefs.getBoolean(KEY_AVOID_TOLLS, false) ? "On" : "Off",
                () -> prefs.edit().putBoolean(KEY_AVOID_TOLLS, !prefs.getBoolean(KEY_AVOID_TOLLS, false)).apply());
        addSettingRow(ctx, "Avoid Highways", () -> prefs.getBoolean(KEY_AVOID_HIGHWAYS, false) ? "On" : "Off",
                () -> prefs.edit().putBoolean(KEY_AVOID_HIGHWAYS, !prefs.getBoolean(KEY_AVOID_HIGHWAYS, false)).apply());
        addSettingRow(ctx, "Ignore Live Traffic", () -> prefs.getBoolean(KEY_IGNORE_LIVE_TRAFFIC, false) ? "On" : "Off",
                () -> prefs.edit().putBoolean(KEY_IGNORE_LIVE_TRAFFIC, !prefs.getBoolean(KEY_IGNORE_LIVE_TRAFFIC, false)).apply());
        // Multi-option settings open a drop-down (user 2026-12-05) instead of cycling one value per tap.
        final String[] units = {"FromLocale", "Metric", "Imperial"};
        addChoiceRow(ctx, "Distances", new String[]{unitsLabel(units[0]), unitsLabel(units[1]), unitsLabel(units[2])},
                () -> Math.max(0, java.util.Arrays.asList(units).indexOf(prefs.getString(KEY_DISTANCE_UNITS, "FromLocale"))),
                i -> { prefs.edit().putString(KEY_DISTANCE_UNITS, units[i]).apply(); show(); });
        addChoiceRow(ctx, "Voice", VOICE_LEVEL_NAMES, this::voiceLevel, this::setVoiceLevel);
        String[] voiceNames = new String[NavVoice.CHOICES.length];
        for (int i = 0; i < voiceNames.length; i++) {
            String c = NavVoice.CHOICES[i];
            voiceNames[i] = c.equals(NavVoice.GOOGLE) ? "Google (phone)" : c.equals(NavVoice.GOOGLE_ONLINE) ? c
                    : c + (NavVoice.hasRelay() ? "" : " (no token: Google plays)");
        }
        addChoiceRow(ctx, "Spoken Voice", voiceNames,
                () -> java.util.Arrays.asList(NavVoice.CHOICES).indexOf(spokenVoice()),
                i -> {
                    prefs.edit().putString(KEY_SPOKEN_VOICE, NavVoice.CHOICES[i]).apply();
                    if (running) voice.prefetch(spokenVoice(), routeLines());
                });
        addChoiceRow(ctx, "Voice Volume", VOICE_VOLUME_NAMES, this::voiceVolumeChoice,
                i -> prefs.edit().putInt(KEY_VOICE_VOLUME, i).apply());
        addSettingRow(ctx, "Directions Wake Device", () -> prefs.getBoolean(KEY_WAKE_DEVICE, true) ? "On" : "Off",
                () -> prefs.edit().putBoolean(KEY_WAKE_DEVICE, !prefs.getBoolean(KEY_WAKE_DEVICE, true)).apply());
        addSettingRow(ctx, "Directions on Radio", () -> prefs.getBoolean(KEY_DIRECTIONS_ON_RADIO, false) ? "On" : "Off",
                () -> prefs.edit().putBoolean(KEY_DIRECTIONS_ON_RADIO, !prefs.getBoolean(KEY_DIRECTIONS_ON_RADIO, false)).apply());
        addSettingRow(ctx, "Directions Pause Spoken Audio", () -> prefs.getBoolean(KEY_PAUSE_SPOKEN_AUDIO, true) ? "On" : "Off",
                () -> prefs.edit().putBoolean(KEY_PAUSE_SPOKEN_AUDIO, !prefs.getBoolean(KEY_PAUSE_SPOKEN_AUDIO, true)).apply());
        FrameLayout.LayoutParams setLp = new FrameLayout.LayoutParams(-1, -2, Gravity.CENTER);
        setLp.setMargins(px(24), 0, px(24), 0);
        addView(settingsPanel, setLp);

        // recenterPill — round 60 pt 'Recenter' button (iOS RecenterButton, simrc-0045 frame x 16, y 670.7 on a 874 pt
        // screen -> 143.3 pt above the bottom), shown when the map was moved during a live trip; tap = follow the car again.
        // STAND-IN glyph (navigation arrow; SF Symbols are not on Android).
        NavIcon rc = new NavIcon(ctx, "recenter");
        rc.setContentDescription("Recenter");
        rc.setBackground(glassButton());
        rc.setElevation(glassShadow());
        rc.setVisibility(GONE);
        rc.setOnClickListener(v -> { if (overlay == null) return; if (stepsMode) stepsGo(stepsIdx); else overlay.recenter(); });
        recenterPill = rc;
        FrameLayout.LayoutParams rcLp = new FrameLayout.LayoutParams(px(60), px(60), Gravity.BOTTOM | Gravity.START);
        rcLp.setMargins(px(16), 0, 0, px(143.3f));
        addView(recenterPill, rcLp);
        // compass — round 60 pt button at the left under the sign (iOS 'CompassView', simrc-0025 frame x 16, y 224, value
        // "Heading: N degrees"): tick ring with a red north mark that turns with the map and the heading's letter in the
        // middle. iOS shows it once the map is no longer following the car (moved by hand, overview); tap = north up.
        // STAND-IN artwork (MKCompassButton drawing not extracted; ring/letter drawn by eye from simrc-0025).
        compass = new CompassView(ctx);
        compass.setContentDescription("Compass");
        compass.setBackground(glassButton());
        compass.setElevation(glassShadow());
        compass.setVisibility(GONE);
        compass.setOnClickListener(v -> { DiagLog.log("iosnav compass tapped -> north up"); if (overlay != null) overlay.northUp(); });
        FrameLayout.LayoutParams cpLp = new FrameLayout.LayoutParams(px(60), px(60), Gravity.TOP | Gravity.START);
        cpLp.setMargins(px(16), px(8 + 24 + 58 + 14 + 5 + 10 + 12), 0, 0);
        addView(compass, cpLp);
        // failCard — white rounded card in the middle: "Directions Not Available" (iOS Maps string) title, the reason in grey,
        // and two blue actions "Try Again" / "End Route". Shown when a live trip gets no route (no network, HTTP error…).
        failCard = new LinearLayout(ctx);
        failCard.setOrientation(LinearLayout.VERTICAL);
        failCard.setBackground(round(0xFFFFFFFF, 30, 30, 30, 30));
        failCard.setElevation(12 * dp);
        failCard.setPadding(px(22), px(22), px(22), px(6));
        failCard.setVisibility(GONE);
        failCard.setClickable(true);
        failTitle = label(ctx, 22, Typeface.create("sans-serif-medium", Typeface.BOLD), LABEL);
        failTitle.setText("Directions Not Available");
        failText = label(ctx, 17, Typeface.DEFAULT, SECONDARY_LABEL);
        failCard.addView(failTitle); failCard.addView(failText);
        LinearLayout failButtons = new LinearLayout(ctx);
        failButtons.setOrientation(LinearLayout.HORIZONTAL);
        for (String bt : new String[]{"Try Again", "End Route"}) {
            TextView b = label(ctx, 17, Typeface.create("sans-serif-medium", Typeface.NORMAL), bt.equals("End Route") ? SYSTEM_RED : 0xFF007AFF);
            b.setText(bt);
            b.setGravity(Gravity.CENTER);
            b.setOnClickListener(v -> {
                DiagLog.log("iosnav fail card " + bt);
                if (bt.equals("Try Again") && session != null) session.retry();
                else if (onEnd != null) onEnd.run();
            });
            failButtons.addView(b, new LinearLayout.LayoutParams(0, px(56), 1f));
        }
        failCard.addView(failButtons, new LinearLayout.LayoutParams(-1, -2));
        FrameLayout.LayoutParams fcLp = new FrameLayout.LayoutParams(-1, -2, Gravity.CENTER);
        fcLp.setMargins(px(24), 0, px(24), 0);
        addView(failCard, fcLp);

        // ---------------- voiceSheet: iOS 'Voice Controls' card (iOS 26.1 Simulator simrc-0070 + its a11y tree) ----------------
        // Card 8 pt from the screen sides and bottom; title 'Voice Controls' + 'Close' (42.2 pt, x 336.4); three segments
        // 'Muted' / 'Alerts Only' / 'Unmuted' (113.6 x 76.8 pt, 3.5 pt apart, first at x 27.2) in a grey capsule, the chosen
        // one a white capsule, captions under them; 'Volume' header; grouped rows 'Louder' / 'Normal' / 'Softer' (355.3 x
        // 65.3 pt from x 23.4) with a round waveform icon (blue when chosen) and a blue check. Opens from the speaker button
        // and the tray's 'Voice Controls' row. Closes by itself after a few seconds with no input (Simulator: open at seq 70,
        // still open at 71, gone by 72; exact delay not read -> live hook NAV_VOICE_SHEET_AUTOCLOSE_S, default 4 s STAND-IN).
        // STAND-IN: card radius, title/caption sizes and fills measured by eye; slide-up uses the tray card curve.
        // NOT iOS: the small 'More Settings' line at the bottom keeps our settings panel reachable (user asked for a
        // visible way in, 2026-12-05).
        voiceScrim = new View(ctx);
        voiceScrim.setVisibility(GONE);
        voiceScrim.setOnClickListener(v -> closeVoiceSheet("scrim"));
        addView(voiceScrim, new FrameLayout.LayoutParams(-1, -1));
        voiceSheet = new LinearLayout(ctx);
        voiceSheet.setOrientation(LinearLayout.VERTICAL);
        voiceSheet.setBackground(round(GLASS_STANDIN, 44, 44, 44, 44));
        voiceSheet.setElevation(12 * dp);
        voiceSheet.setPadding(px(15.4f), px(22), px(15.4f), px(14));
        voiceSheet.setClickable(true);
        voiceSheet.setVisibility(GONE);
        LinearLayout vHead = new LinearLayout(ctx);
        vHead.setOrientation(LinearLayout.HORIZONTAL);
        vHead.setGravity(Gravity.CENTER_VERTICAL);
        TextView vTitle = label(ctx, 30, Typeface.DEFAULT_BOLD, LABEL);
        vTitle.setText("Voice Controls");
        LinearLayout.LayoutParams vtLp = new LinearLayout.LayoutParams(0, -2, 1f);
        vtLp.leftMargin = px(12);
        vHead.addView(vTitle, vtLp);
        TextView vClose = label(ctx, 24, Typeface.DEFAULT, LABEL);
        vClose.setText("✕");
        vClose.setGravity(Gravity.CENTER);
        vClose.setContentDescription("Close");
        vClose.setOnClickListener(v -> closeVoiceSheet("x"));
        vHead.addView(vClose, new LinearLayout.LayoutParams(px(42.2f), px(42.2f)));
        voiceSheet.addView(vHead, new LinearLayout.LayoutParams(-1, -2));
        LinearLayout segs = new LinearLayout(ctx);
        segs.setOrientation(LinearLayout.HORIZONTAL);
        segs.setBackground(round(0x14000000, 42, 42, 42, 42));
        segs.setPadding(px(3.8f), px(3.8f), px(3.8f), px(3.8f));
        LinearLayout caps = new LinearLayout(ctx);
        caps.setOrientation(LinearLayout.HORIZONTAL);
        String[][] segDefs = {{"audio2", "Muted"}, {"audio1", "Alerts Only"}, {"audio0", "Unmuted"}};
        for (int i = 0; i < segDefs.length; i++) {
            final int lv = VOICE_SEG_LEVEL[i];
            FrameLayout cell = new FrameLayout(ctx);
            cell.addView(new NavIcon(ctx, segDefs[i][0]), new FrameLayout.LayoutParams(-1, -1));
            cell.setContentDescription(segDefs[i][1]);
            cell.setOnClickListener(v -> { setVoiceLevel(lv); refreshVoiceSheet(); bumpVoiceSheet(); });
            LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(0, px(76.8f), 1f);
            if (i > 0) cLp.leftMargin = px(3.5f);
            segs.addView(cell, cLp);
            voiceSegs.add(cell);
            TextView cap = label(ctx, 17, Typeface.create("sans-serif-medium", Typeface.NORMAL), SECONDARY_LABEL);
            cap.setText(segDefs[i][1]);
            cap.setGravity(Gravity.CENTER_HORIZONTAL);
            caps.addView(cap, new LinearLayout.LayoutParams(0, -2, 1f));
            voiceSegLabels.add(cap);
        }
        LinearLayout.LayoutParams segLp = new LinearLayout.LayoutParams(-1, -2);
        segLp.topMargin = px(15.4f);
        voiceSheet.addView(segs, segLp);
        LinearLayout.LayoutParams capLp = new LinearLayout.LayoutParams(-1, -2);
        capLp.topMargin = px(10);
        voiceSheet.addView(caps, capLp);
        TextView volHead = label(ctx, 20, Typeface.DEFAULT_BOLD, LABEL);
        volHead.setText("Volume");
        LinearLayout.LayoutParams vhLp = new LinearLayout.LayoutParams(-2, -2);
        vhLp.leftMargin = px(4); vhLp.topMargin = px(28); vhLp.bottomMargin = px(12);
        voiceSheet.addView(volHead, vhLp);
        LinearLayout volGroup = trayGroup(ctx);
        String[][] volDefs = {{"wave2", "Louder"}, {"wave1", "Normal"}, {"wave0", "Softer"}};
        for (int i = 0; i < volDefs.length; i++) {
            final int choice = VOLUME_ROW_CHOICE[i];
            if (i > 0) {
                View h = new View(ctx);
                h.setBackgroundColor(0x26000000);
                LinearLayout.LayoutParams hLp = new LinearLayout.LayoutParams(-1, Math.max(1, Math.round(0.5f * dp)));
                hLp.leftMargin = px(64.3f); hLp.rightMargin = px(15);
                volGroup.addView(h, hLp);
            }
            NavIcon wave = new NavIcon(ctx, volDefs[i][0]);
            TextView check = label(ctx, 22, Typeface.DEFAULT_BOLD, 0xFF007AFF);
            check.setText("✓");
            trayRow(ctx, volGroup, wave, volDefs[i][1], () -> {
                prefs.edit().putInt(KEY_VOICE_VOLUME, choice).apply();
                DiagLog.log("iosnav voice volume=" + VOICE_VOLUME_NAMES[choice]);
                refreshVoiceSheet(); bumpVoiceSheet();
            });
            LinearLayout row = (LinearLayout) volGroup.getChildAt(volGroup.getChildCount() - 1);
            LinearLayout.LayoutParams ckLp = new LinearLayout.LayoutParams(-2, -2);
            ckLp.rightMargin = px(20);
            row.addView(check, ckLp);
            volumeRows.add(new View[]{wave, check});
        }
        voiceSheet.addView(volGroup, new LinearLayout.LayoutParams(-1, -2));
        TextView more = label(ctx, 15, Typeface.DEFAULT, 0xFF007AFF);
        more.setText("More Settings");
        more.setGravity(Gravity.CENTER);
        more.setOnClickListener(v -> { closeVoiceSheet("more"); openSettings(); });
        LinearLayout.LayoutParams moreLp = new LinearLayout.LayoutParams(-1, px(40));
        moreLp.topMargin = px(8);
        voiceSheet.addView(more, moreLp);
        FrameLayout.LayoutParams vsLp = new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM);
        vsLp.setMargins(px(8), 0, px(8), px(8));
        addView(voiceSheet, vsLp);
        buildMapSheet(ctx);

        updateAudioButton();
        if (isNight()) applyNight();
        refreshGlassLook();
    }

    // Voice Controls segment order -> guidance level (0 all, 1 alerts only, 2 muted) and volume row order -> volume choice.
    private static final int[] VOICE_SEG_LEVEL = {2, 1, 0};
    private static final int[] VOLUME_ROW_CHOICE = {2, 1, 0};

    /** Rounded grouped-list background used by the expanded tray and the Voice Controls card. STAND-IN fill/radius. */
    private LinearLayout trayGroup(Context ctx) {
        LinearLayout g = new LinearLayout(ctx);
        g.setOrientation(LinearLayout.VERTICAL);
        g.setBackground(round(0x0F000000, 32.6f, 32.6f, 32.6f, 32.6f));
        return g;
    }

    /**
     * One iOS 'NavigationCell' row (65.3 pt): 38 pt round icon 12.6 pt in, title 20 pt 13.7 pt after it (positions from the
     * Simulator screenshots simrc-0042 / simrc-0070). Adds it to group and returns the title.
     */
    private TextView trayRow(Context ctx, LinearLayout group, View icon, String title, Runnable onTap) {
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(px(12.6f), 0, 0, 0);
        row.addView(icon, new LinearLayout.LayoutParams(px(38), px(38)));
        TextView t = label(ctx, 20, Typeface.DEFAULT, LABEL);
        t.setText(title);
        t.setMaxLines(1);
        LinearLayout.LayoutParams tLp = new LinearLayout.LayoutParams(0, -2, 1f);
        tLp.leftMargin = px(13.7f);
        row.addView(t, tLp);
        row.setOnClickListener(v -> { DiagLog.log("iosnav row " + title); onTap.run(); });
        group.addView(row, new LinearLayout.LayoutParams(-1, px(65.3f)));
        return t;
    }

    /** Add Stop card on/off with its tap-outside layer; reason: row | x | outside | back | picked <name> | end. */
    private void showCategories(boolean show, String reason) {
        if (show == (categoryList.getVisibility() == VISIBLE && categoryList.getAlpha() > 0f)) return;
        categoryScrim.setVisibility(show ? VISIBLE : GONE);
        fade(categoryList, show);
        DiagLog.log("iosnav add stop " + (show ? "open" : "close reason=" + reason));
    }

    private final Runnable voiceAutoClose = () -> closeVoiceSheet("auto");

    /** Purpose: one persisted navigation-mode mapping, shared with MapActivity entry.
     * Invocation: GO/demo entry and Map card selections. Contract: satellite wins over building mode;
     * nav3D independently controls camera tilt, including Satellite. Verification: javac/source checks. */
    static int navMapMode(SharedPreferences p, int current) {
        // A choice counts only once made in the nav Map card (key saved); until then the browse mode stays, as before
        // 8b7afb7: plain Map -> 3D (iOS nav is the tilted 3D map), 3D / Flyover / Satellite kept (user 2026-12-05).
        boolean sat = p.contains("navSatellite") ? p.getBoolean("navSatellite", false) : current == NativeMapView.MODE_SATELLITE;
        // Satellite + 3D Map = Flyover (photo-3D), Satellite alone = flat imagery (user 2026-12-07 "this combo should be
        // Flyover"). A browse-mode Flyover is kept only until a Standard/Satellite choice is saved, so tapping Standard
        // after Satellite+3D leaves Flyover.
        boolean threeD = p.getBoolean("nav3D", true);
        if (sat) return threeD ? NativeMapView.MODE_FLYOVER : NativeMapView.MODE_SATELLITE;
        boolean keepFlyover = current == NativeMapView.MODE_FLYOVER && !p.contains("navSatellite");
        if (!p.contains("nav3D")) return keepFlyover ? current : NativeMapView.MODE_3D;
        return !threeD ? NativeMapView.MODE_MAP : keepFlyover ? current : NativeMapView.MODE_3D;
    }

    private static float mapTune(String key, double fallback) {
        return (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl(key, fallback);
    }
    private static int mapColor(String key, int fallback) {
        return (int) (long) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl(key, fallback);   // via long: opaque ARGB > Integer.MAX_VALUE
    }
    /** Purpose: one UI-side glass mode. Invocation: glass construction, Map switch and pre-draw refresh.
     * Contract: the saved choice defaults off; NAV_GLASS_IOS_LOOK > 0 forces it on until the live hook is cleared.
     * Verification: source/javac only; phone switch unexercised. */
    private boolean iosGlassLook() { return prefs.getBoolean("navGlassIos", false) || mapTune("NAV_GLASS_IOS_LOOK", 0) > 0; }

    /** Purpose/Visual: dark sign glass, including Then and step-list rows, over the blurred map.
     * Invocation: every sign drawable build. Contract: classic uses NAV_BUTTON_GLASS_ALPHA (0.6);
     * iOS Glass uses NAV_SIGN_TINT_ALPHA (0.70); clamp to 0..1. Verification: source/javac; phone unexercised. */
    private int signGlass() { return applyAlpha(SIGN_GLASS, Math.max(0f, Math.min(1f, iosGlassLook() ? mapTune("NAV_SIGN_TINT_ALPHA", 0.70) : mapTune("NAV_BUTTON_GLASS_ALPHA", 0.6)))); }

    /** Purpose/Visual: white/day or NIGHT_CARD/night tray glass over the blurred map.
     * Invocation: every tray drawable build. Contract: classic shares NAV_BUTTON_GLASS_ALPHA (0.6);
     * iOS Glass uses NAV_TRAY_GLASS_ALPHA (0.55); clamp to 0..1. Verification: source/javac; phone unexercised. */
    private int trayGlass() { if (isNight()) return NIGHT_CARD;   // night: solid dark card, as before the glass change
        return applyAlpha(0xFFFFFFFF, Math.max(0f, Math.min(1f, iosGlassLook() ? mapTune("NAV_TRAY_GLASS_ALPHA", 0.55) : mapTune("NAV_BUTTON_GLASS_ALPHA", 0.6)))); }

    /** Purpose: rebuild retained glass drawables when the saved or live mode changes.
     * Invocation: construction, demo/live start, Map > iOS Glass tap, and changed mode at pre-draw.
     * Contract: UI thread; preserve Steps styling, Then/list corner joins, list contents/scroll and ongoing motion.
     * Only the saved preference crosses to GL; that thread reads the live hook itself, avoiding a latched override.
     * Visual: tray, sign/list and all five round buttons change together; other cards retain their own materials.
     * Verification: source/javac only; phone/GPU appearance unexercised. */
    private void refreshGlassLook() {
        appliedIosGlassLook = iosGlassLook();
        GlassBlurPass.setIosLook(prefs.getBoolean("navGlassIos", false));
        tray.setBackground(round(trayGlass(), 40, 40, 40, 40));
        boolean square = listPanel.getVisibility() == VISIBLE || thenRow.getVisibility() == VISIBLE;
        banner.setBackground(round(stepsMode ? STEPS_SIGN : signGlass(), MD_SIGN_RADIUS, MD_SIGN_RADIUS,
                square ? 0 : MD_SIGN_RADIUS, square ? 0 : MD_SIGN_RADIUS));
        thenRow.setBackground(thenBackground(listPanel.getVisibility() != VISIBLE));
        listPanel.setBackground(round(signGlass(), 0, 0, MD_SIGN_RADIUS, MD_SIGN_RADIUS));
        for (int i = 0; i < stepList.getChildCount(); i++)
            stepList.getChildAt(i).setBackground(round(signGlass(), MD_SIGN_RADIUS, MD_SIGN_RADIUS, MD_SIGN_RADIUS, MD_SIGN_RADIUS));
        // night: applyNight owns the round buttons (dark #2C2C2E / NIGHT_CARD); only day buttons take the glass mode
        if (!isNight()) for (View v : new View[]{overviewButton, audioButton, mapButton, recenterPill, compass}) v.setBackground(glassButton());
        refreshMapSheet(false);
        if (glassMap != null) glassMap.requestRender();
    }

    /** Purpose: extend navigation to the physical bottom while protecting actual navigation buttons.
     * Invocation: MapActivity's UI inset listener. Contract: raw inset is retained for diagnostics; the tappable
     * inset is zero for pass-through gesture areas, so the tray can sit over the home-indicator area.
     * Visual: 8 pt above the physical bottom, or above buttons plus 4 pt. Verification: source/javac only. */
    void setNavigationInsets(int bottom, int buttons) {
        navBottomInset = Math.max(0, bottom); navButtonInset = Math.max(0, buttons);
        updateBottomLayout();
    }

    /** Purpose/Visual: keep the tray, road and Recenter pills together as the tray grows or insets/tunables change.
     * Invocation: insets and pre-draw. Contract: UI thread; layout params change only when their value changes;
     * Voice/Map cards share the button-safe bottom padding, while their existing own margins remain intact.
     * Verification: javac and inset arithmetic checks; device layout/animation unexercised. */
    private void updateBottomLayout() {
        if (getPaddingBottom() != navButtonInset) setPadding(0, 0, 0, navButtonInset);
        int bottom = Math.max(px(mapTune("NAV_TRAY_BOTTOM_PT", 8)), navButtonInset + px(mapTune("NAV_TRAY_NAV_GAP_PT", 4)));
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) tray.getLayoutParams();
        int margin = bottom - navButtonInset;
        if (lp.bottomMargin != margin) { lp.bottomMargin = margin; tray.setLayoutParams(lp); }
        if (tray.getHeight() > 0) {
            FrameLayout.LayoutParams roadLp = (FrameLayout.LayoutParams) roadPill.getLayoutParams();
            int roadBottom = margin + tray.getHeight() + px(mapTune("NAV_ROAD_TRAY_GAP_PT", 30));
            if (roadLp.bottomMargin != roadBottom) { roadLp.bottomMargin = roadBottom; roadPill.setLayoutParams(roadLp); }
            FrameLayout.LayoutParams rcLp = (FrameLayout.LayoutParams) recenterPill.getLayoutParams();
            int rcBottom = margin + tray.getHeight() + px(mapTune("NAV_RECENTER_TRAY_GAP_PT", 16.3));
            if (rcLp.bottomMargin != rcBottom) { rcLp.bottomMargin = rcBottom; recenterPill.setLayoutParams(rcLp); }
        }
        // iOS viewable rect for the follow camera: below the top sign, above the road-name pill (or the card when hidden)
        if (overlay != null && tray.getHeight() > 0) {
            float viewBottom = roadPill.getVisibility() == VISIBLE && roadPill.getHeight() > 0 ? roadPill.getTop() : tray.getTop();
            // Opening the tray (Dropped Pin / Add Stop / End Route rows = endRow) must not move the camera: measure
            // from the CLOSED tray, so add back the revealed rows (user recording 09:16 - the car slid up under the
            // sign while the tray was open, and back down when it closed). Also holds while dragging (height animates).
            if (endRow.getVisibility() == VISIBLE && endRow.getHeight() > 0) {
                android.view.ViewGroup.LayoutParams rowLp = endRow.getLayoutParams();
                int rowMargins = rowLp instanceof android.view.ViewGroup.MarginLayoutParams
                        ? ((android.view.ViewGroup.MarginLayoutParams) rowLp).topMargin + ((android.view.ViewGroup.MarginLayoutParams) rowLp).bottomMargin : 0;
                viewBottom += endRow.getHeight() + rowMargins;
            }
            overlay.setChromeInsets(signTop.getBottom(), viewBottom);
        }
        if (!trayInsetLogged) {
            trayInsetLogged = true;
            DiagLog.log("iosnav tray bottom px=" + bottom + " navInset=" + navBottomInset);
        }
    }
    private GradientDrawable mapRound(int color, float radius) { return round(color, radius, radius, radius, radius); }

    /** Purpose: Map card matching the Voice Controls container, header, segments and volume rows.
     * Invocation: third right-column circle. Contract: UI thread; every tap refreshes the timeout;
     * preferences are read on open, and every user action uses the existing auto-uploaded DiagLog.
     * Visual: bottom glass card, Map title and round Close X, Standard/Satellite capsules, 3D Map and iOS Glass switches.
     * All new visual sizes/colors/timing have NAV_MAP_* live hooks. Verification: compile/source only; UI unexercised. */
    private void buildMapSheet(Context ctx) {
        mapScrim = new View(ctx);
        mapScrim.setVisibility(GONE);
        mapScrim.setOnClickListener(v -> closeMapSheet("scrim"));
        addView(mapScrim, new FrameLayout.LayoutParams(-1, -1));
        mapSheet = new MapCard(ctx);
        mapSheet.setOrientation(LinearLayout.VERTICAL);
        mapSheet.setBackground(mapRound(mapColor("NAV_MAP_CARD_COLOR", GLASS_STANDIN), mapTune("NAV_MAP_CARD_RADIUS_PT", 44)));
        mapSheet.setElevation(mapTune("NAV_MAP_CARD_ELEVATION_PT", 12) * dp);
        mapSheet.setPadding(px(mapTune("NAV_MAP_PAD_H_PT", 15.4)), px(mapTune("NAV_MAP_PAD_TOP_PT", 22)),
                px(mapTune("NAV_MAP_PAD_H_PT", 15.4)), px(mapTune("NAV_MAP_PAD_BOTTOM_PT", 14)));
        mapSheet.setOnClickListener(v -> DiagLog.log("iosnav map card tap"));
        mapSheet.setVisibility(GONE);
        LinearLayout head = new LinearLayout(ctx);
        head.setGravity(Gravity.CENTER_VERTICAL);
        TextView title = label(ctx, mapTune("NAV_MAP_TITLE_PT", 30), Typeface.DEFAULT_BOLD, LABEL);
        title.setText("Map");
        LinearLayout.LayoutParams titleLp = new LinearLayout.LayoutParams(0, -2, 1f);
        titleLp.leftMargin = px(mapTune("NAV_MAP_TITLE_INSET_PT", 12));
        head.addView(title, titleLp);
        TextView close = label(ctx, mapTune("NAV_MAP_CLOSE_FONT_PT", 24), Typeface.DEFAULT, LABEL);
        close.setText("✕"); close.setGravity(Gravity.CENTER); close.setContentDescription("Close");
        float closeSize = mapTune("NAV_MAP_CLOSE_SIZE_PT", 42.2);
        close.setBackground(mapRound(mapColor("NAV_MAP_CLOSE_COLOR", TERTIARY_FILL), closeSize / 2));
        close.setOnClickListener(v -> closeMapSheet("x"));
        head.addView(close, new LinearLayout.LayoutParams(px(closeSize), px(closeSize)));
        mapSheet.addView(head, new LinearLayout.LayoutParams(-1, -2));
        LinearLayout segs = new LinearLayout(ctx), caps = new LinearLayout(ctx);
        segs.setBackground(mapRound(mapColor("NAV_MAP_SEGMENT_COLOR", 0x14000000), mapTune("NAV_MAP_SEGMENT_RADIUS_PT", 42)));
        int pad = px(mapTune("NAV_MAP_SEGMENT_PAD_PT", 3.8));
        segs.setPadding(pad, pad, pad, pad);
        String[][] defs = {{"mapstd", "Standard"}, {"globe", "Satellite"}};
        for (int i = 0; i < defs.length; i++) {
            final boolean satellite = i == 1;
            FrameLayout cell = new FrameLayout(ctx);
            cell.addView(new NavIcon(ctx, defs[i][0]), new FrameLayout.LayoutParams(-1, -1));
            cell.setContentDescription(defs[i][1]);
            cell.setOnClickListener(v -> {
                prefs.edit().putBoolean("navSatellite", satellite).apply();
                applyNavMap(); refreshMapSheet(true);
                DiagLog.log("iosnav map style=" + (satellite ? "Satellite" : "Standard"));
            });
            LinearLayout.LayoutParams cellLp = new LinearLayout.LayoutParams(0, px(mapTune("NAV_MAP_SEGMENT_HEIGHT_PT", 76.8)), 1f);
            if (i > 0) cellLp.leftMargin = px(mapTune("NAV_MAP_SEGMENT_GAP_PT", 3.5));
            segs.addView(cell, cellLp); mapSegs.add(cell);
            TextView cap = label(ctx, mapTune("NAV_MAP_CAPTION_PT", 17), Typeface.create("sans-serif-medium", Typeface.NORMAL), SECONDARY_LABEL);
            cap.setText(defs[i][1]); cap.setGravity(Gravity.CENTER_HORIZONTAL);
            caps.addView(cap, new LinearLayout.LayoutParams(0, -2, 1f)); mapSegLabels.add(cap);
        }
        LinearLayout.LayoutParams segLp = new LinearLayout.LayoutParams(-1, -2);
        segLp.topMargin = px(mapTune("NAV_MAP_SEGMENT_TOP_PT", 15.4)); mapSheet.addView(segs, segLp);
        LinearLayout.LayoutParams capLp = new LinearLayout.LayoutParams(-1, -2);
        capLp.topMargin = px(mapTune("NAV_MAP_CAPTION_TOP_PT", 10)); mapSheet.addView(caps, capLp);
        LinearLayout group = trayGroup(ctx);
        group.setBackground(mapRound(mapColor("NAV_MAP_ROW_COLOR", 0x0F000000), mapTune("NAV_MAP_ROW_RADIUS_PT", 32.6)));
        map3DRow = addMapSwitchRow(ctx, group, "cube", "3D Map", () -> {
            boolean on = !prefs.getBoolean("nav3D", true);
            prefs.edit().putBoolean("nav3D", on).apply(); applyNavMap(); refreshMapSheet(true);
            DiagLog.log("iosnav map 3D=" + on);
        });
        mapGlassRow = addMapSwitchRow(ctx, group, "glass", "iOS Glass", () -> {
            boolean on = !iosGlassLook();
            prefs.edit().putBoolean("navGlassIos", on).apply();
            refreshGlassLook(); refreshMapSheet(true);
            DiagLog.log("iosnav glass ios=" + on);
        });
        LinearLayout.LayoutParams groupLp = new LinearLayout.LayoutParams(-1, -2);
        groupLp.topMargin = px(mapTune("NAV_MAP_ROW_TOP_PT", 28)); mapSheet.addView(group, groupLp);
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM);
        int margin = px(mapTune("NAV_MAP_CARD_MARGIN_PT", 8)); lp.setMargins(margin, 0, margin, margin); addView(mapSheet, lp);
    }

    /** Purpose/Visual: shared Map-card row: grey icon well, label, green/grey track and white sliding knob.
     * Invocation: buildMapSheet for 3D Map and iOS Glass. Contract: reuse the existing NAV_MAP_* geometry,
     * colors and explicit easing; row owns taps, refreshMapSwitch owns state. Verification: source/javac only. */
    private View addMapSwitchRow(Context ctx, LinearLayout group, String kind, String title, Runnable onTap) {
        LinearLayout row = new LinearLayout(ctx); row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(px(mapTune("NAV_MAP_ROW_INSET_PT", 12.6)), 0, px(mapTune("NAV_MAP_ROW_END_PT", 20)), 0);
        NavIcon cube = new NavIcon(ctx, kind);
        cube.setInk(mapColor(kind.equals("glass") ? "NAV_MAP_GLASS_INK" : "NAV_MAP_CUBE_INK", 0xFF8E8E93));
        cube.setBackground(mapRound(mapColor("NAV_MAP_ICON_WELL_COLOR", 0x14000000), mapTune("NAV_MAP_ICON_WELL_RADIUS_PT", 19)));
        int iconSize = px(mapTune("NAV_MAP_ROW_ICON_PT", 38)); row.addView(cube, new LinearLayout.LayoutParams(iconSize, iconSize));
        TextView name = label(ctx, mapTune("NAV_MAP_ROW_TEXT_PT", 20), Typeface.DEFAULT, LABEL); name.setText(title);
        LinearLayout.LayoutParams nameLp = new LinearLayout.LayoutParams(0, -2, 1f);
        nameLp.leftMargin = px(mapTune("NAV_MAP_ROW_TEXT_GAP_PT", 13.7)); row.addView(name, nameLp);
        FrameLayout track = new FrameLayout(ctx);
        track.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        row.addView(track, new LinearLayout.LayoutParams(px(mapTune("NAV_MAP_SWITCH_WIDTH_PT", 51)), px(mapTune("NAV_MAP_SWITCH_HEIGHT_PT", 31))));
        View mapSwitchKnob = new View(ctx);
        float knobSize = mapTune("NAV_MAP_SWITCH_KNOB_PT", 27);
        mapSwitchKnob.setBackground(mapRound(mapColor("NAV_MAP_SWITCH_KNOB_COLOR", 0xFFFFFFFF), knobSize / 2));
        mapSwitchKnob.setElevation(mapTune("NAV_MAP_SWITCH_SHADOW_PT", 2) * dp);
        FrameLayout.LayoutParams knobLp = new FrameLayout.LayoutParams(px(knobSize), px(knobSize), Gravity.TOP | Gravity.LEFT);
        knobLp.leftMargin = knobLp.topMargin = px(mapTune("NAV_MAP_SWITCH_INSET_PT", 2)); track.addView(mapSwitchKnob, knobLp);
        row.setOnClickListener(v -> onTap.run());
        group.addView(row, new LinearLayout.LayoutParams(-1, px(mapTune("NAV_MAP_ROW_HEIGHT_PT", 65.3))));
        return row;
    }

    /** Purpose/Invocation: count input anywhere inside Map, even on noninteractive padding/title.
     * Contract: preserve normal child dispatch and restart the timer through the entire touch sequence.
     * Visual: unchanged glass card. Verification: source/compile only. */
    private final class MapCard extends LinearLayout {
        MapCard(Context ctx) { super(ctx); }
        @Override public boolean dispatchTouchEvent(MotionEvent event) {
            if (mapOpen) bumpMapSheet();
            return super.dispatchTouchEvent(event);
        }
    }

    /** Purpose: apply saved style and tilt together without assuming a live overlay exists.
     * Invocation: Map selections and demo/live startup; Steps keeps its own framing.
     * Contract: setMode first, then camera (which cancels competing mode tilt); no IO on UI.
     * Verification: javac/source only; actual camera/card taps remain device-unexercised. */
    private void applyNavMap() {
        if (stepsMode || glassMap == null) return;
        glassMap.setMode(navMapMode(prefs, glassMap.mode()));
        boolean flat = !prefs.getBoolean("nav3D", true);
        if (live && overlay != null) { overlay.setFlat(flat); return; }
        // Demo / no overlay: GLIDE the tilt. A one-shot setNavCamera here (8b7afb7) ran stopMotion() and jumped the pitch,
        // which cut off setMode's 0.5 s Map->3D tilt on the demo GO (phone log d9cc963: "mode 3D tiltMs=500" then
        // "start demo" 2 ms later; user 2026-12-05 "removed the smooth transition into nav"). Same 0.5 s / ease-in-out.
        final NativeMapView m = glassMap;
        final float from = m.pitch(), to = flat ? 0f : (float) Math.toRadians(mapTune("NAV_FOLLOW_PITCH_DEG", 45));
        if (navTiltAnim != null) navTiltAnim.cancel();
        if (Math.abs(to - from) < 1e-3f) return;
        navTiltAnim = android.animation.ValueAnimator.ofFloat(0f, 1f);
        navTiltAnim.setDuration((long) mapTune("TESTAPP_3D_TILT_MS", 500));
        navTiltAnim.setInterpolator(IOS_EASE_IN_OUT);
        navTiltAnim.addUpdateListener(a -> m.setNavCamera(m.centerLat(), m.centerLng(), m.zoomValue(), m.bearingRad(),
                from + (to - from) * (float) a.getAnimatedValue(), 0.5f));
        navTiltAnim.start();
        DiagLog.log("iosnav map tilt glide deg " + Math.round(Math.toDegrees(from)) + "->" + Math.round(Math.toDegrees(to)));
    }
    private android.animation.ValueAnimator navTiltAnim;   // demo Map-card / GO tilt glide (applyNavMap)

    private final Runnable mapAutoClose = () -> closeMapSheet("auto");
    private void toggleMapSheet() { if (mapOpen) closeMapSheet("toggle"); else openMapSheet(); }

    /** Purpose: Voice Controls-style Map lifecycle, with mutually exclusive sheets.
     * Invocation: Map button, Close/outside/Back/timeout/end. Contract: UI-only; callbacks are
     * removed on close/release; canceled exit cannot hide a reopened sheet. Visual: same card slide/curve.
     * Verification: javac/source lifecycle review only; Android UI unexercised. */
    private void openMapSheet() {
        if (mapOpen || stepsMode) return;
        closeVoiceSheet("map"); mapOpen = true; refreshMapSheet(false);
        mapScrim.setVisibility(VISIBLE); mapSheet.animate().cancel();
        mapSheet.setTranslationY(getHeight()); mapSheet.setVisibility(VISIBLE);
        mapSheet.animate().translationY(0).setDuration((long) mapTune("NAV_MAP_CARD_MS", IOS_CARD_MS)).setInterpolator(IOS_CARD_CURVE).start();
        bumpMapSheet();
        if (android.os.Build.VERSION.SDK_INT >= 33 && mapBackCb == null && getContext() instanceof android.app.Activity) {
            android.window.OnBackInvokedCallback cb = () -> closeMapSheet("back");
            ((android.app.Activity) getContext()).getOnBackInvokedDispatcher()
                    .registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, cb);
            mapBackCb = cb;
        }
        DiagLog.log("iosnav map open satellite=" + prefs.getBoolean("navSatellite", false) + " 3D=" + prefs.getBoolean("nav3D", true));
    }

    private void closeMapSheet(String reason) {
        if (!mapOpen) return;
        mapOpen = false; ui.removeCallbacks(mapAutoClose); mapScrim.setVisibility(GONE);
        mapSheet.animate().cancel();
        mapSheet.animate().translationY(mapSheet.getHeight() + px(mapTune("NAV_MAP_CARD_MARGIN_PT", 8)))
                .setDuration((long) mapTune("NAV_MAP_CARD_MS", IOS_CARD_MS)).setInterpolator(IOS_CARD_CURVE)
                .withEndAction(() -> { if (!mapOpen) mapSheet.setVisibility(GONE); }).start();
        if (android.os.Build.VERSION.SDK_INT >= 33 && mapBackCb != null && getContext() instanceof android.app.Activity) {
            ((android.app.Activity) getContext()).getOnBackInvokedDispatcher()
                    .unregisterOnBackInvokedCallback((android.window.OnBackInvokedCallback) mapBackCb);
            mapBackCb = null;
        }
        DiagLog.log("iosnav map close reason=" + reason);
    }

    private void bumpMapSheet() {
        ui.removeCallbacks(mapAutoClose);
        long ms = Math.round(1000d * mapTune("NAV_MAP_SHEET_AUTOCLOSE_S", 6));
        if (mapOpen && ms > 0) ui.postDelayed(mapAutoClose, ms);
    }

    /** Purpose/Visual: white selected capsule, real saved captions, green/grey iOS switch and sliding white knob.
     * Invocation: open or selection. Contract: satellite accepts tilt (shared pitched selection/projection);
     * knob animation is explicit ease-in-out, canceled before reuse. Verification: javac/source only. */
    private void refreshMapSheet(boolean animate) {
        int label = isNight() ? NIGHT_LABEL : LABEL, secondary = isNight() ? NIGHT_SECONDARY : SECONDARY_LABEL;
        boolean satellite = glassMap != null ? glassMap.mode() == NativeMapView.MODE_SATELLITE
                || (glassMap.mode() == NativeMapView.MODE_FLYOVER && prefs.getBoolean("navSatellite", false))   // Satellite + 3D = Flyover
                : prefs.getBoolean("navSatellite", false);
        boolean on = prefs.getBoolean("nav3D", true);   // segments show the map actually on screen (browse mode may be kept)
        for (int i = 0; i < mapSegs.size(); i++) {
            boolean chosen = satellite == (i == 1); FrameLayout cell = mapSegs.get(i);
            cell.setSelected(chosen);
            cell.setBackground(chosen ? mapRound(mapColor("NAV_MAP_CHOSEN_COLOR", isNight() ? 0xFF3A3A3C : 0xFFFFFFFF), mapTune("NAV_MAP_CHOSEN_RADIUS_PT", 38.4)) : null);
            ((NavIcon) cell.getChildAt(0)).setInk(chosen ? label : mapColor("NAV_MAP_UNCHOSEN_INK", 0xFF8E8E93));
            mapSegLabels.get(i).setTextColor(chosen ? label : secondary);
        }
        refreshMapSwitch(map3DRow, "3D Map", on, animate);
        refreshMapSwitch(mapGlassRow, "iOS Glass", iosGlassLook(), animate);
    }

    /** Purpose/Visual: shared selected/accessibility state and green/grey switch drawing for both Map rows.
     * Invocation: refreshMapSheet. Contract: row child 2 is the track, its child 0 is the knob; cancel the prior
     * explicit ease-in-out translation before reuse. Verification: source/javac; real taps unexercised. */
    private void refreshMapSwitch(View row, String title, boolean on, boolean animate) {
        row.setContentDescription(title + ", " + (on ? "on" : "off")); row.setSelected(on);
        View mapSwitchTrack = ((LinearLayout) row).getChildAt(2);
        View mapSwitchKnob = ((FrameLayout) mapSwitchTrack).getChildAt(0);
        float radius = mapTune("NAV_MAP_SWITCH_HEIGHT_PT", 31) / 2;
        mapSwitchTrack.setBackground(mapRound(on ? mapColor("NAV_MAP_SWITCH_ON_COLOR", 0xFF34C759) : mapColor("NAV_MAP_SWITCH_OFF_COLOR", 0x29787880), radius));
        float x = on ? px(mapTune("NAV_MAP_SWITCH_WIDTH_PT", 51)) - px(mapTune("NAV_MAP_SWITCH_KNOB_PT", 27)) - 2 * px(mapTune("NAV_MAP_SWITCH_INSET_PT", 2)) : 0;
        mapSwitchKnob.animate().cancel();
        if (animate) mapSwitchKnob.animate().translationX(x).setDuration((long) mapTune("NAV_MAP_SWITCH_MS", 200)).setInterpolator(IOS_EASE_IN_OUT).start();
        else mapSwitchKnob.setTranslationX(x);
    }

    private void toggleVoiceSheet() { if (voiceOpen) closeVoiceSheet("toggle"); else openVoiceSheet(); }

    /** Slides the Voice Controls card up from the bottom (tray card curve) and starts its auto-close timer. */
    private void openVoiceSheet() {
        if (voiceOpen) return;
        closeMapSheet("voice");
        voiceOpen = true;
        refreshVoiceSheet();
        voiceScrim.setVisibility(VISIBLE);
        voiceSheet.animate().cancel();
        voiceSheet.setTranslationY(getHeight());
        voiceSheet.setVisibility(VISIBLE);
        voiceSheet.animate().translationY(0).setDuration(IOS_CARD_MS).setInterpolator(IOS_CARD_CURVE).start();
        bumpVoiceSheet();
        if (android.os.Build.VERSION.SDK_INT >= 33 && voiceBackCb == null && getContext() instanceof android.app.Activity) {
            android.window.OnBackInvokedCallback cb = () -> closeVoiceSheet("back");
            ((android.app.Activity) getContext()).getOnBackInvokedDispatcher()
                    .registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, cb);
            voiceBackCb = cb;
        }
        DiagLog.log("iosnav voice controls open level=" + VOICE_LEVEL_NAMES[voiceLevel()] + " volume=" + VOICE_VOLUME_NAMES[voiceVolumeChoice()]);
    }

    /** reason: x | scrim | toggle | auto | back | more | end. */
    private void closeVoiceSheet(String reason) {
        if (!voiceOpen) return;
        voiceOpen = false;
        ui.removeCallbacks(voiceAutoClose);
        voiceScrim.setVisibility(GONE);
        voiceSheet.animate().cancel();
        voiceSheet.animate().translationY(voiceSheet.getHeight() + px(8)).setDuration(IOS_CARD_MS).setInterpolator(IOS_CARD_CURVE)
                .withEndAction(() -> { if (!voiceOpen) voiceSheet.setVisibility(GONE); }).start();
        if (android.os.Build.VERSION.SDK_INT >= 33 && voiceBackCb != null && getContext() instanceof android.app.Activity) {
            ((android.app.Activity) getContext()).getOnBackInvokedDispatcher()
                    .unregisterOnBackInvokedCallback((android.window.OnBackInvokedCallback) voiceBackCb);
            voiceBackCb = null;
        }
        DiagLog.log("iosnav voice controls close reason=" + reason);
    }

    /** (Re)starts the auto-close timer; any tap in the card counts as input. 0 or less = never auto-close. */
    private void bumpVoiceSheet() {
        ui.removeCallbacks(voiceAutoClose);
        long ms = Math.round(1000 * com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_VOICE_SHEET_AUTOCLOSE_S", 4d));
        if (ms > 0) ui.postDelayed(voiceAutoClose, ms);
    }

    /** Chosen segment = white capsule, black glyph and caption; chosen volume row = blue icon + check. */
    private void refreshVoiceSheet() {
        int label = isNight() ? NIGHT_LABEL : LABEL, secondary = isNight() ? NIGHT_SECONDARY : SECONDARY_LABEL;
        for (int i = 0; i < voiceSegs.size(); i++) {
            boolean on = VOICE_SEG_LEVEL[i] == voiceLevel();
            View cell = voiceSegs.get(i);
            cell.setBackground(on ? round(isNight() ? 0xFF3A3A3C : 0xFFFFFFFF, 38.4f, 38.4f, 38.4f, 38.4f) : null);
            ((NavIcon) ((FrameLayout) cell).getChildAt(0)).setInk(on ? label : 0xFF8E8E93);
            voiceSegLabels.get(i).setTextColor(on ? label : secondary);
        }
        for (int i = 0; i < volumeRows.size(); i++) {
            boolean on = VOLUME_ROW_CHOICE[i] == voiceVolumeChoice();
            NavIcon icon = (NavIcon) volumeRows.get(i)[0];
            icon.setBackground(round(on ? 0xFF007AFF : 0x14000000, 19, 19, 19, 19));
            icon.setInk(on ? 0xFFFFFFFF : 0xFF8E8E93);
            volumeRows.get(i)[1].setVisibility(on ? VISIBLE : INVISIBLE);
        }
    }

    /** 'Overview Mode' <-> 'Turn-by-Turn Mode' (iOS: same button, glyph and label swap; simrc-0024 -> simrc-0027). */
    private void toggleOverview() {
        setOverviewMode(!overviewMode);
        if (live && overlay != null) { if (overviewMode) overlay.overview(); else overlay.recenter(); }
        DiagLog.log("iosnav " + (overviewMode ? "overview mode" : "turn-by-turn mode") + (live ? "" : " (demo: no map camera)"));
    }

    private void setOverviewMode(boolean on) {
        overviewMode = on;
        if (overviewButton == null) return;
        overviewButton.setKind(on ? "tbt" : "route");
        overviewButton.setContentDescription(on ? "Turn-by-Turn Mode" : "Overview Mode");
    }

    /**
     * Arrival (simrc-0096): sign, buttons, speed sign and road pill go away; the tray shows the title and
     * '<distance> to <destination>' with End Route under it. sub = the grey line.
     */
    private void showArrival(String sub) { showArrival("Arrived", sub); }

    private void showArrival(String title, String sub) {
        if (!sub.contentEquals(arrivalSub.getText())) arrivalSub.setText(sub);
        if (!title.contentEquals(arrivalTitle.getText())) arrivalTitle.setText(title);
        if (arrivedShown) return;
        arrivedShown = true;
        if (listExpanded) toggleStepList();
        ChangeBounds grow = new ChangeBounds();
        grow.setDuration(IOS_CARD_MS);
        grow.setInterpolator(IOS_CARD_CURVE);
        TransitionManager.beginDelayedTransition(IosNavView.this, grow);
        trayGrabber.setVisibility(GONE); trayMetrics.setVisibility(GONE); arrivalBox.setVisibility(VISIBLE);
        for (int i = 0; i < endRow.getChildCount() - 1; i++) endRow.getChildAt(i).setVisibility(GONE);   // End Route only
        endRow.setVisibility(VISIBLE);
        fade(signTop, false); fade(buttonColumn, false); fade(roadPill, false);
        if (speedSignView.getVisibility() == VISIBLE) fade(speedSignView, false);
        DiagLog.log("iosnav arrival tray \"" + sub + "\"");
    }

    /** Undo showArrival (new trip / restart). */
    private void resetArrival() {
        arrivedShown = false;
        trayGrabber.setVisibility(VISIBLE); trayMetrics.setVisibility(VISIBLE); arrivalBox.setVisibility(GONE);
        for (int i = 0; i < endRow.getChildCount(); i++) endRow.getChildAt(i).setVisibility(VISIBLE);
        for (View v : new View[]{signTop, buttonColumn, roadPill}) { v.animate().cancel(); v.setAlpha(1f); v.setVisibility(VISIBLE); }
    }

    /** Short maneuver words for the band under 'Rerouting…' (iOS 'Turn left'; the other wordings are STAND-IN). */
    private static String shortManeuver(String arrow) {
        switch (arrow) {
            case "right": return "Turn right";
            case "left": return "Turn left";
            case "merge_right": return "Keep right";
            case "merge_left": return "Keep left";
            case "exit_right": return "Exit right";
            case "exit_left": return "Exit left";
            case "uturn_rhd0": case "uturn_side1": return "Make a U-turn";
            default: return "Continue";
        }
    }

    private void updateRerouteNext(boolean rerouting) {
        DemoStep s = steps.get(Math.max(0, Math.min(steps.size() - 1, step)));
        // iOS 26.1 (simrc-0024): compact 'Rerouting…' sign, no band under it. Band kept behind hook NAV_REROUTE_NEXT_BAND (0 off).
        boolean show = rerouting && com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_REROUTE_NEXT_BAND", 0d) > 0
                && !s.arrow.equals("reroute") && !s.arrow.equals("arrival");
        if (show) { rerouteNextArrow.setKind(s.arrow); rerouteNextText.setText(shortManeuver(s.arrow)); }
        rerouteNext.setVisibility(show ? VISIBLE : GONE);
    }

    // ---------------- Night appearance (gap list "Automatic night appearance") ----------------
    // Dark when the phone is in dark mode (Android's day/night signal; iOS switches its own way, not read).
    // Cards use NavigationMaterialColor dark #1C1C1E (Maps.app Assets.car, VERIFIED earlier); text white / UIKit dark
    // secondaryLabel (235,235,245 @ 60%); the round buttons' black glyphs turn white. The sign is already dark glass.
    private static final int NIGHT_CARD = 0xFF1C1C1E, NIGHT_LABEL = 0xFFFFFFFF, NIGHT_SECONDARY = 0x99EBEBF5;
    private boolean isNight() {
        return (getResources().getConfiguration().uiMode & android.content.res.Configuration.UI_MODE_NIGHT_MASK)
                == android.content.res.Configuration.UI_MODE_NIGHT_YES;
    }
    private void applyNight() {
        View[] cards = {tray, roadPill, settingsPanel, categoryList, incidentCard, failCard, recenterPill, voiceSheet, compass, mapSheet};
        float[] radii = {40, 14, 14, 14, 30, 30, 30, 44, 30, mapTune("NAV_MAP_CARD_RADIUS_PT", 44)};
        if (recenterPill instanceof NavIcon) ((NavIcon) recenterPill).setInk(NIGHT_LABEL);
        for (int i = 0; i < cards.length; i++) if (cards[i] != null) cards[i].setBackground(round(cards[i] == tray ? trayGlass() : NIGHT_CARD, radii[i], radii[i], radii[i], radii[i]));
        for (int i = 0; i < ((LinearLayout) buttonColumn).getChildCount(); i++) {
            View b = ((LinearLayout) buttonColumn).getChildAt(i);
            b.setBackground(round(0xFF2C2C2E, 30, 30, 30, 30));
            if (b instanceof NavIcon) ((NavIcon) b).setInk(NIGHT_LABEL);
        }
        recolor(this);
        DiagLog.log("iosnav night appearance on");
    }
    private void recolor(View v) {
        if (v == banner || v == thenRow || v == listPanel) return;   // dark glass sign keeps its own colours
        if (v instanceof TextView) {
            TextView t = (TextView) v; int c = t.getCurrentTextColor();
            if (c == LABEL) t.setTextColor(NIGHT_LABEL); else if (c == SECONDARY_LABEL) t.setTextColor(NIGHT_SECONDARY);
        }
        if (v instanceof android.view.ViewGroup) {
            android.view.ViewGroup g = (android.view.ViewGroup) v;
            for (int i = 0; i < g.getChildCount(); i++) recolor(g.getChildAt(i));
        }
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
        settingsRows.addView(row);
    }

    private interface Choice { int get(); }
    private interface Pick { void set(int index); }

    // settingChoiceRow — same look as settingRow (name left, blue current value right); tapping the row opens a
    // drop-down menu (PopupMenu) anchored under the blue value, listing every option with a check mark on the
    // current one. Picking an item applies it and updates the blue value.
    private void addChoiceRow(Context ctx, String name, String[] options, Choice current, Pick pick) {
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, px(10), 0, px(10));
        TextView n = label(ctx, 17, Typeface.DEFAULT, LABEL);
        n.setText(name);
        TextView v = label(ctx, 17, Typeface.DEFAULT, 0xFF007AFF);   // UIKit systemBlue
        v.setText(options[current.get()]);
        row.addView(n, new LinearLayout.LayoutParams(0, -2, 1f));
        row.addView(v);
        row.setOnClickListener(x -> {
            android.widget.PopupMenu menu = new android.widget.PopupMenu(ctx, v, Gravity.END);
            for (int i = 0; i < options.length; i++) menu.getMenu().add(0, i, i, options[i]);
            menu.getMenu().setGroupCheckable(0, true, true);
            menu.getMenu().getItem(current.get()).setChecked(true);
            menu.setOnMenuItemClickListener(item -> {
                pick.set(item.getItemId());
                v.setText(options[current.get()]);
                DiagLog.log("iosnav setting " + name + "=" + options[current.get()]);
                return true;
            });
            menu.show();
        });
        settingsRows.addView(row);
    }

    private static String unitsLabel(String u) { return u.equals("Metric") ? "Kilometres" : u.equals("Imperial") ? "Miles" : "Region default"; }

    private void toggleSettings() { if (settingsOpen) closeSettings("toggle"); else openSettings(); }

    // Fades the card (and the invisible tap-outside layer) in, 0.25 s ease-in-out like the other nav controls.
    private void openSettings() {
        if (settingsOpen) return;
        settingsOpen = true;
        settingsScrim.setVisibility(VISIBLE);
        fade(settingsPanel, true);
        registerSettingsBack();
        DiagLog.log("iosnav settings open");
    }

    // Fades the card out. reason: x | back | scrim | toggle | end.
    private void closeSettings(String reason) {
        if (!settingsOpen) return;
        settingsOpen = false;
        settingsScrim.setVisibility(GONE);
        fade(settingsPanel, false);
        unregisterSettingsBack();
        DiagLog.log("iosnav settings close reason=" + reason);
    }

    /** Back button: closes the sheet and returns true; returns false when it was not open (normal back then runs). */
    boolean closeSettingsForBack() {
        if (detailsSheet != null && detailsSheet.getVisibility() == VISIBLE) { closeDetails("back"); return true; }
        if (mapOpen) { closeMapSheet("back"); return true; }
        if (voiceOpen) { closeVoiceSheet("back"); return true; }
        if (categoryList.getVisibility() == VISIBLE) { showCategories(false, "back"); return true; }
        if (!settingsOpen) return false;
        closeSettings("back");
        return true;
    }

    // etaTray drag (user 2026-12-05: "this menu is a button, not draggable"): dragging the tray's top area (grabber +
    // arrival/min/mi row) up reveals the action rows and End Route under the finger, dragging down hides them. On release
    // it settles open or closed by direction of a fast flick, otherwise by whether more than half is showing, using the
    // tray's CardAnimation curve (IOS_CARD_MS / IOS_CARD_CURVE). A touch that never moves past the touch slop is a tap and
    // runs the existing tap-to-toggle. Velocity is tracked in screen coordinates because the header moves with the card.
    private boolean dragTray(View v, MotionEvent e) {
        MotionEvent screen = MotionEvent.obtain(e);
        screen.setLocation(e.getRawX(), e.getRawY());
        try {
            switch (e.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    if (arrivedShown) return false;
                    dragStartY = e.getRawY();
                    trayDragging = false;
                    if (dragVel != null) dragVel.recycle();
                    dragVel = android.view.VelocityTracker.obtain();
                    dragVel.addMovement(screen);
                    return true;
                case MotionEvent.ACTION_MOVE: {
                    if (dragVel != null) dragVel.addMovement(screen);
                    float dy = e.getRawY() - dragStartY;
                    if (!trayDragging && Math.abs(dy) > android.view.ViewConfiguration.get(getContext()).getScaledTouchSlop()) {
                        trayDragging = true;
                        if (trayAnim != null) trayAnim.cancel();
                        endRow.animate().cancel();
                        endRow.setAlpha(1f);
                        trayFullH = trayRowsFullHeight();
                        trayStartH = endRow.getVisibility() == VISIBLE ? endRow.getHeight() : 0;
                        setTrayRowsHeight(trayStartH);
                        endRow.setVisibility(VISIBLE);
                    }
                    if (trayDragging) setTrayRowsHeight(Math.round(Math.max(0f, Math.min(trayFullH, trayStartH - dy))));
                    return true;
                }
                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_CANCEL: {
                    float vy = 0f;
                    if (dragVel != null) {
                        dragVel.addMovement(screen);
                        dragVel.computeCurrentVelocity(1000);
                        vy = dragVel.getYVelocity();
                        dragVel.recycle();
                        dragVel = null;
                    }
                    if (!trayDragging) {
                        if (e.getActionMasked() == MotionEvent.ACTION_UP) v.performClick();   // plain tap: existing toggle
                        return true;
                    }
                    trayDragging = false;
                    int h = endRow.getLayoutParams().height;
                    boolean open = vy < -800 * dp || (vy <= 800 * dp && h > trayFullH / 2);
                    settleTray(open);
                    DiagLog.log("iosnav tray drag -> " + (open ? "expanded" : "collapsed") + " vy=" + Math.round(vy));
                    return true;
                }
                default:
                    return true;
            }
        } finally {
            screen.recycle();
        }
    }

    // Full height of the tray rows (actions + End Route) at the tray's current width.
    private int trayRowsFullHeight() {
        int w = tray.getWidth() - tray.getPaddingLeft() - tray.getPaddingRight();
        endRow.measure(View.MeasureSpec.makeMeasureSpec(Math.max(1, w), View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED));
        return endRow.getMeasuredHeight();
    }

    // Shows only the top h pixels of the tray rows (the rest is clipped), so the card grows/shrinks under the finger.
    private void setTrayRowsHeight(int h) {
        android.view.ViewGroup.LayoutParams lp = endRow.getLayoutParams();
        lp.height = h;
        endRow.setLayoutParams(lp);
    }

    // Eases the tray rows from their current height to fully open or fully closed, then restores wrap-content
    // (open) or GONE (closed) so the existing tap-to-toggle keeps working.
    private void settleTray(boolean open) {
        int from = endRow.getLayoutParams().height;
        int to = open ? trayFullH : 0;
        if (trayAnim != null) trayAnim.cancel();
        trayAnim = android.animation.ValueAnimator.ofInt(from, to);
        trayAnim.setDuration(IOS_CARD_MS);
        trayAnim.setInterpolator(IOS_CARD_CURVE);
        trayAnim.addUpdateListener(a -> setTrayRowsHeight((Integer) a.getAnimatedValue()));
        trayAnim.addListener(new android.animation.AnimatorListenerAdapter() {
            private boolean cancelled;
            @Override public void onAnimationCancel(android.animation.Animator a) { cancelled = true; }
            @Override public void onAnimationEnd(android.animation.Animator a) {
                if (cancelled) return;
                if (!open) endRow.setVisibility(GONE);
                setTrayRowsHeight(android.view.ViewGroup.LayoutParams.WRAP_CONTENT);
            }
        });
        trayAnim.start();
    }

    // Android 13+ back gestures go to an OnBackInvokedCallback while the sheet is open; older back presses reach
    // MapActivity.onBackPressed, which calls closeSettingsForBack(). Either path closes the sheet once.
    private void registerSettingsBack() {
        if (android.os.Build.VERSION.SDK_INT < 33 || settingsBackCb != null || !(getContext() instanceof android.app.Activity)) return;
        android.window.OnBackInvokedCallback cb = () -> closeSettings("back");
        ((android.app.Activity) getContext()).getOnBackInvokedDispatcher()
                .registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, cb);
        settingsBackCb = cb;
    }

    private void unregisterSettingsBack() {
        if (android.os.Build.VERSION.SDK_INT < 33 || settingsBackCb == null || !(getContext() instanceof android.app.Activity)) return;
        ((android.app.Activity) getContext()).getOnBackInvokedDispatcher()
                .unregisterOnBackInvokedCallback((android.window.OnBackInvokedCallback) settingsBackCb);
        settingsBackCb = null;
    }

    private void showIncident() {
        if (incidentCard.getVisibility() != VISIBLE) fade(incidentCard, true);
        speak("Crash reported ahead");
        DiagLog.log("iosnav incident shown");
    }

    private int voiceLevel() { return Math.max(0, Math.min(2, prefs.getInt(KEY_VOICE_LEVEL, 0))); }

    // Sets the guidance level (audio button cycle and the "Voice" drop-down both land here).
    private void setVoiceLevel(int level) {
        prefs.edit().putInt(KEY_VOICE_LEVEL, level).apply();
        updateAudioButton();
        if (voiceLevel() != 0) voice.stop();
        DiagLog.log("iosnav voice level=" + VOICE_LEVEL_NAMES[voiceLevel()]);
    }

    private void updateAudioButton() {
        if (audioButton == null) return;
        int l = voiceLevel();
        audioButton.setKind("audio" + l);   // speaker + waves / speaker + warning (alerts only) / speaker slashed
        audioButton.setContentDescription(VOICE_LEVEL_NAMES[l]);
    }

    /** 0.25 s ease-in-out show/hide used for every nav control (GroupAnimation default). */
    static void fade(View v, boolean show) {
        v.animate().cancel();
        if (show) { v.setAlpha(0f); v.setVisibility(VISIBLE); v.animate().alpha(1f).setDuration(IOS_ANIM_MS).setInterpolator(IOS_EASE_IN_OUT).start(); }
        else v.animate().alpha(0f).setDuration(IOS_ANIM_MS).setInterpolator(IOS_EASE_IN_OUT).withEndAction(() -> v.setVisibility(GONE)).start();
    }

    private int voiceVolumeChoice() {
        int c = prefs.getInt(KEY_VOICE_VOLUME, 1);   // VolumeUserChoice default 1 = Normal
        return c >= 0 && c <= 2 ? c : 1;              // out of range -> Normal (as _volumeFromUserPreference)
    }

    // Prompts play as navigation guidance speech. Focus is transient + may-duck; with Pause Spoken Audio on,
    // apps that play speech and opted in (setWillPauseWhenDucked) pause instead of ducking. Exact parity with
    // iOS's AVAudioSession handling is UNVERIFIED.
    static final android.media.AudioAttributes NAV_SPEECH = new android.media.AudioAttributes.Builder()
            .setUsage(android.media.AudioAttributes.USAGE_ASSISTANCE_NAVIGATION_GUIDANCE)
            .setContentType(android.media.AudioAttributes.CONTENT_TYPE_SPEECH).build();

    private String spokenVoice() {
        String v = prefs.getString(KEY_SPOKEN_VOICE, NavVoice.CHOICES[0]);
        return java.util.Arrays.asList(NavVoice.CHOICES).contains(v) ? v : NavVoice.CHOICES[0];
    }

    private void speak(String text) {
        if (voiceLevel() != 0) return;   // alerts-only / muted: no turn prompts
        // Audio focus is taken by NavVoice when the prompt really starts (and given back when it ends).
        float vol = Math.min(1f, VOICE_VOLUMES[voiceVolumeChoice()]);
        wakeForPrompt();
        voice.speak(spokenVoice(), text, vol, null);
        DiagLog.log("iosnav speak vol=" + VOICE_VOLUME_NAMES[voiceVolumeChoice()] + "(" + vol + ")"
                + " pauseSpoken=" + prefs.getBoolean(KEY_PAUSE_SPOKEN_AUDIO, true) + " \"" + text + "\"");
    }

    /**
     * "Directions Wake Device": when the screen is off, light it for the prompt (10 s) so the sign is visible.
     * Uses a screen wake lock with ACQUIRE_CAUSES_WAKEUP (deprecated API but still honoured; needs WAKE_LOCK).
     */
    @SuppressWarnings("deprecation")
    private void wakeForPrompt() {
        if (!prefs.getBoolean(KEY_WAKE_DEVICE, true)) return;
        android.os.PowerManager pm = (android.os.PowerManager) getContext().getSystemService(Context.POWER_SERVICE);
        if (pm == null || pm.isInteractive()) return;
        android.os.PowerManager.WakeLock wl = pm.newWakeLock(android.os.PowerManager.SCREEN_BRIGHT_WAKE_LOCK
                | android.os.PowerManager.ACQUIRE_CAUSES_WAKEUP, "iosmaps:navprompt");
        wl.acquire(10_000);
        DiagLog.log("iosnav wake device for prompt");
    }

    /** First prompt of a step (spoken as the step starts): "<distance>, <instruction>". */
    private String farLine(DemoStep s, float meters) {
        return formatDistance(meters).replace("ft", "feet").replace("mi", "miles") + ", " + instruction(s.arrow, s.road);
    }

    /** Every line the route can speak, so NavVoice can make the Gemini audio before it is needed. */
    private java.util.List<String> routeLines() {
        java.util.List<String> l = new java.util.ArrayList<>();
        if (realSteps != null) {
            for (NavRoute.Step rs : realSteps) for (NavRoute.Line ln : rs.spoken) l.add(lineText(ln));
            return l;
        }
        for (DemoStep s : DEMO) {
            if (s.arrow.equals("reroute")) { l.add("Rerouting"); continue; }
            l.add(farLine(s, s.meters));
            l.add(instruction(s.arrow, s.road));
        }
        l.add("Crash reported ahead");
        return l;
    }

    /**
     * iOS spoken line ready for TTS: written road names (NavRoute.Line.forVoice, no voice here reads Apple phonetics)
     * with "{distance}" filled in. The distance words are a STAND-IN: iOS's spoken distance formatter (rounding,
     * "a quarter mile" style phrases) has not been read from iOS yet.
     */
    private String lineText(NavRoute.Line ln) { return lineTextFor(ln, isMetric()); }

    /** Same, usable without a view (NavPrompter speaks live trips from the service side). */
    static String lineTextFor(NavRoute.Line ln, boolean metric) {
        String t = ln.forVoice(0, false);
        return ln.distanceMeters >= 0 ? t.replace("{distance}", spokenDistance(ln.distanceMeters, metric)) : t.replace("{distance}", "a moment");
    }

    /** STAND-IN spoken distance: "500 feet", "0.3 miles", "1 mile", "12 miles" / "200 metres", "1.5 kilometres". */
    static String spokenDistance(float meters, boolean metric) {
        if (metric) {
            if (meters < 1000) return Math.max(50, Math.round(meters / 50f) * 50) + " metres";
            float km = meters / 1000f;
            return km >= 10 ? Math.round(km) + " kilometres" : String.format(java.util.Locale.US, "%.1f kilometres", km);
        }
        float mi = meters / 1609.344f;
        if (mi < 0.1f) return Math.max(100, Math.round(meters * 3.28084f / 100f) * 100) + " feet";
        if (mi >= 10) return Math.round(mi) + " miles";
        String v = String.format(java.util.Locale.US, "%.1f", mi);
        return v.equals("1.0") ? "1 mile" : v + " miles";
    }

    private boolean isMetric() { return isMetric(prefs); }

    static boolean isMetric(SharedPreferences prefs) {
        String u = prefs.getString(KEY_DISTANCE_UNITS, "FromLocale");
        return u.equals("Metric") || (u.equals("FromLocale") && !java.util.Locale.getDefault().getCountry().matches("US|LR|MM|GB"));
    }

    /** iOS maneuver type -> the arrow outlines we have (11 MapKit shapes; iOS has more, so some share one: STAND-IN). */
    static String arrowFor(String m) {
        m = m.replace("STEP_MANEUVER_TYPE_", "");
        if (m.startsWith("ARRIVE") || m.startsWith("WAYPOINT_STOP")) return "arrival";
        if (m.contains("U_TURN")) return "uturn_rhd0";
        if (m.equals("RESUME_ROUTE")) return "proceed";
        // slight turns: the diagonal (merge) outline is closer than a full 90-degree turn (iOS has its own slight shapes,
        // not extracted). Roundabout / ferry / tunnel / toll types still fall through to straight: STAND-IN, the MapKit
        // roundabout and ferry arrow builders were not run in the arrow emulator yet.
        if (m.equals("SLIGHT_LEFT_TURN")) return "merge_left";
        if (m.equals("SLIGHT_RIGHT_TURN")) return "merge_right";
        if (m.equals("HIGHWAY_OFF_RAMP_LEFT")) return "exit_left";
        if (m.equals("OFF_RAMP") || m.equals("HIGHWAY_OFF_RAMP_RIGHT")) return "exit_right";
        if (m.equals("KEEP_LEFT") || m.equals("CHANGE_HIGHWAY_LEFT")) return "merge_left";
        if (m.equals("KEEP_RIGHT") || m.equals("CHANGE_HIGHWAY_RIGHT") || m.equals("ON_RAMP")) return "merge_right";
        if (m.contains("LEFT")) return "left";
        if (m.contains("RIGHT")) return "right";
        if (m.startsWith("START_ROUTE") || m.equals("LEAVE_ORIGIN")) return "start";   // 'Start on <road>' sign (GO capture ~1.0 s)
        return "straight";
    }

    private static String laneArrow(String c) {
        if (c.contains("UTURN") || c.contains("U_TURN")) return "uturn_rhd0";
        if (c.contains("LEFT")) return c.contains("SLIGHT") ? "merge_left" : "left";
        if (c.contains("RIGHT")) return c.contains("SLIGHT") ? "merge_right" : "right";
        return "straight";
    }

    /** One real iOS step -> the sign model. Road: first road name, else iOS's sign text. Lanes: the LANE_MANEUVER set. */
    private static DemoStep fromReal(NavRoute.Step r) {
        String road = !r.names.isEmpty() ? r.names.get(0) : !r.sign.isEmpty() ? r.sign : r.list;
        if (r.exit != null && !r.exit.isEmpty()) road = "Exit " + r.exit + " · " + road;
        String[] lanes = null; int hi = -1;
        NavRoute.LaneSet use = null;
        for (NavRoute.LaneSet ls : r.lanes) if (ls.type.equals("LANE_MANEUVER")) use = ls;
        if (use == null && !r.lanes.isEmpty()) use = r.lanes.get(0);
        if (use != null && !use.lanes.isEmpty()) {
            lanes = new String[use.lanes.size()];
            for (int i = 0; i < lanes.length; i++) {
                NavRoute.Lane l = use.lanes.get(i);
                lanes[i] = l.arrows.isEmpty() ? "straight" : laneArrow(l.arrows.get(0));
                if (l.ok && hi < 0) hi = i;   // STAND-IN: LaneStrip lights one lane; iOS lights every lane with ok
            }
        }
        return new DemoStep(arrowFor(r.maneuver), road, (float) r.distanceMeters, lanes, hi);
    }

    /** Asks the box relay for the real iOS route; on success swaps it in at the first step. Falls back to the demo. */
    private void loadRealRoute() {
        final int gen = ++routeGen;
        NavRoute.fetch(DEMO_ORIGIN[0], DEMO_ORIGIN[1], DEST_LL[0], DEST_LL[1], "drive", new NavRoute.Callback() {
            @Override public void onRoutes(java.util.List<NavRoute> routes) {
                post(() -> {
                    if (gen != routeGen || !running) return;
                    if (routes.isEmpty() || routes.get(0).steps.isEmpty()) { DiagLog.log("iosnav route empty -> demo"); return; }
                    NavRoute r = routes.get(0);
                    java.util.List<DemoStep> s = new java.util.ArrayList<>();
                    for (NavRoute.Step rs : r.steps) s.add(fromReal(rs));
                    realSteps = r.steps; steps = s;
                    step = 0; metersLeft = steps.get(0).meters; shownStep = -1; spokenStep = -1; spokenLines.clear();
                    tripSeconds = r.expectedTimeSec; tripMeters = (float) r.distanceMeters;
                    voice.prefetch(spokenVoice(), routeLines());
                    DiagLog.log("iosnav route real name=" + r.name + " steps=" + s.size() + " m=" + Math.round(r.distanceMeters)
                            + " s=" + r.expectedTimeSec + " lines=" + routeLines().size());
                    show();
                });
            }
            @Override public void onError(String reason) {
                post(() -> DiagLog.log("iosnav route failed (" + reason + ") -> demo route keeps playing"));
            }
        });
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
            case "start": return "Start on " + road;
            default: return "Continue on " + road;
        }
    }

    void setOnEnd(Runnable r) { onEnd = r; }

    /** Starts the demo guidance from the first step; clears any previous trip's reroute placeholders before values. */
    void start() {
        refreshGlassLook();
        setStepsMode(false);   // the demo is always live-style guidance
        detachSession();
        metricsBlank = false;
        for (TextView v : new TextView[]{etaArrival, etaLeft, etaDistance}) blankMetric(v, false);
        demoLaneStep = -1;
        applyNavMap();
        speedSignView.setVisibility(VISIBLE);
        resetArrival(); setOverviewMode(false);
        trayDestName.setText(DEST);
        steps = java.util.Arrays.asList(DEMO); realSteps = null; spokenLines.clear();
        step = 0; metersLeft = DEMO[0].meters; tripSeconds = 23 * 60; tripMeters = 12_400;
        endRow.setVisibility(GONE);
        running = true;
        spokenStep = -1; shownStep = -1; incidentShown = false;
        enterTransition();
        previewStep = -1;
        voice.prefetch(spokenVoice(), routeLines());
        startPill.setText("Getting directions to " + DEST + (prefs.getBoolean(KEY_AVOID_TOLLS, false) ? " avoiding tolls…" : "…"));
        fade(startPill, true);
        ui.postDelayed(() -> fade(startPill, false), 2500);
        DiagLog.log("iosnav start demo steps=" + DEMO.length + " arrowsLoaded=" + arrows.has("straight"));
        loadRealRoute();
        show();
        ui.removeCallbacks(tick);
        ui.postDelayed(tick, 100);
    }

    void stop() {
        if (navTiltAnim != null) navTiltAnim.cancel();   // leaveNavMap's own tilt must not be overridden
        if (live && session != null) session.end("end route tapped");
        detachSession();
        running = false; ui.removeCallbacks(tick); routeGen++;
        closeSettings("end");   // ending the route also closes an open settings sheet (and its back-button hook)
        closeVoiceSheet("end");
        closeMapSheet("end");
        if (categoryList.getVisibility() == VISIBLE) showCategories(false, "end");
        voice.stop();
        DiagLog.log("iosnav stop step=" + step);
    }

    /**
     * Called from MapActivity.onDestroy: release the text-to-speech engine. A LIVE trip is NOT ended (it keeps running
     * in NavService; the next MapActivity re-attaches with startLive).
     */
    void release() {
        detachSession();
        running = false; ui.removeCallbacks(tick); routeGen++;
        closeSettings("end");
        closeVoiceSheet("end");
        closeMapSheet("end");
        voice.release();
    }

    // ---------------------------------------------------------------------------------------------------------------
    // LIVE trip (NavSession). The demo clock is off; each session update sets step / distances / time from NavEngine.
    // ---------------------------------------------------------------------------------------------------------------

    /** Shows a live trip (new or reattached); resets placeholder styling before the initial empty values. */
    void startLive(NavSession s, NavMapOverlay ov) {
        refreshGlassLook();
        detachSession();
        metricsBlank = false;
        for (TextView v : new TextView[]{etaArrival, etaLeft, etaDistance}) blankMetric(v, false);
        lastPhase = null;
        ui.removeCallbacks(tick); routeGen++;
        live = true; running = true; session = s; overlay = ov;
        shownRouteVersion = -1; laneKey = null;
        steps = new java.util.ArrayList<>(java.util.Collections.singletonList(new DemoStep("proceed", s.destName, 0, null, -1)));
        realSteps = null; spokenLines.clear();
        step = 0; metersLeft = 0; shownStep = -1; spokenStep = -1; previewStep = -1;
        speedSignView.setVisibility(GONE);   // no real speed limit source (directions reply has none) -> no sign
        resetArrival(); setOverviewMode(false);
        stepsMode = !s.stepsOnly; setStepsMode(s.stepsOnly); stepsIdx = 0; stepsFramedVersion = -1;
        trayDestName.setText(s.destName);
        endRow.setVisibility(GONE);
        // clear what an earlier trip / the demo left on the sign and tray (review B21)
        road.setText(""); distance.setText(""); lanes.setLanes(null, (boolean[]) null); thenRow.setVisibility(GONE);
        bannerArrow.setKind("proceed"); setMetric(etaArrival, "–"); setMetric(etaLeft, "–"); setMetric(etaDistance, "–");
        ui.removeCallbacks(endPreview);
        ov.setSession(s);
        applyNavMap();
        // Back to following (Recenter / Turn-by-Turn Mode) ends overview; the Recenter button is not shown in overview mode
        // (simrc-0027 has none) — only after the map was moved by hand.
        ov.setOnFollowChanged(() -> {
            if (ov.isFollowing()) setOverviewMode(false);
            boolean want = live && !ov.isFollowing() && !overviewMode;
            if (want != (recenterPill.getVisibility() == VISIBLE)) fade(recenterPill, want);
            boolean wantCompass = live && !ov.isFollowing() && !stepsMode;   // simrc-0025: compass also in overview mode
            if (wantCompass != (compass.getVisibility() == VISIBLE)) fade(compass, wantCompass);
        });
        ov.setOnCamera(compass::invalidate);   // the ring turns with every camera move
        enterTransition();
        DiagLog.log("iosnav live start dest=" + s.destName + " phase=" + s.phase);
        s.addListener(sessionListener);
    }

    boolean isLive() { return live && session != null && !session.isEnded(); }

    private void detachSession() {
        if (session != null) session.removeListener(sessionListener);
        if (overlay != null) { overlay.setSession(null); overlay.setOnFollowChanged(null); overlay.setOnCamera(null); }
        session = null; live = false;
        recenterPill.setVisibility(GONE); compass.setVisibility(GONE); failCard.setVisibility(GONE); startPill.setVisibility(GONE);
    }

    private void onSession(NavSession s) {
        if (s != session) return;
        if (s.isEnded()) { DiagLog.log("iosnav live session ended"); return; }
        // A failed reroute returns to GUIDING on the same step; deferred swaps use the same phase-aware predicate.
        boolean phaseChanged = lastPhase != s.phase;
        lastPhase = s.phase;
        // phase pill: Locating / Getting directions… ; fail card
        String pill = null;
        if (!s.preciseLocation) pill = "Precise Location: Off";
        else if (s.phase == NavSession.Phase.LOCATING) pill = "Locating";
        else if (s.phase == NavSession.Phase.LOADING) pill = "Getting directions to " + s.destName
                + (prefs.getBoolean(KEY_AVOID_TOLLS, false) ? " avoiding tolls…" : "…");
        else if ((s.phase == NavSession.Phase.GUIDING || s.phase == NavSession.Phase.REROUTING)
                && s.secondsWithoutFix() >= (long) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_LOCATING_AFTER_S", 10d))
            pill = "Locating";   // GPS quiet (tunnel / indoors); STAND-IN delay, iOS's not read
        if (pill != null) { if (!pill.contentEquals(startPill.getText())) startPill.setText(pill); if (startPill.getVisibility() != VISIBLE) fade(startPill, true); }
        else if (startPill.getVisibility() == VISIBLE && startPill.getAlpha() == 1f) fade(startPill, false);
        boolean failed = s.phase == NavSession.Phase.FAILED;
        if (failed) failText.setText(failReasonText(s.failReason));
        if (failed != (failCard.getVisibility() == VISIBLE)) fade(failCard, failed);
        if (s.route == null || s.status == null) { overlay.update(); return; }
        if (s.routeVersion != shownRouteVersion) {   // new route (first, reroute, refresh): rebuild the step model
            shownRouteVersion = s.routeVersion;
            java.util.List<DemoStep> m = new java.util.ArrayList<>();
            for (NavRoute.Step rs : s.route.steps) m.add(fromReal(rs));
            steps = m; realSteps = s.route.steps; spokenLines.clear(); shownStep = -1; spokenStep = -1; laneKey = null;
            previewStep = -1; ui.removeCallbacks(endPreview);   // a preview index from the old route must not outlive it (B11)
            if (listExpanded) rebuildStepList();
        }
        if (stepsMode) {   // Steps: the shown step is the one the user swiped to, not the car's; no arrival tray
            stepsIdx = Math.max(0, Math.min(steps.size() - 1, stepsIdx));
            step = stepsIdx; metersLeft = steps.get(step).meters;
            tripSeconds = s.route.expectedTimeSec; tripMeters = (float) s.route.distanceMeters;
            bannerContent.setVisibility(VISIBLE); rerouteRow.setVisibility(GONE); rerouteNext.setVisibility(GONE);
            String title = "To " + s.destName, time = minutesText(s.route.expectedTimeSec);
            if (!title.contentEquals(stepsTitle.getText())) stepsTitle.setText(title);
            if (!time.contentEquals(stepsTime.getText())) stepsTime.setText(time);
            show();
            updateStepsDots();
            if (stepsFramedVersion != s.routeVersion) { stepsFramedVersion = s.routeVersion; frameStepsMap(); }
            overlay.update();
            return;
        }
        NavEngine.Status st = s.status;
        step = Math.max(0, Math.min(steps.size() - 1, st.step));
        metersLeft = (float) st.toManeuver;
        tripSeconds = Math.round(st.remainingSec);
        tripMeters = (float) st.remaining;
        boolean rerouting = s.phase == NavSession.Phase.REROUTING;
        bannerContent.setVisibility(rerouting ? GONE : VISIBLE);
        rerouteRow.setVisibility(rerouting ? VISIBLE : GONE);
        show();
        if (phaseChanged) updateThenSign(step);
        updateRerouteNext(rerouting);
        if (s.phase == NavSession.Phase.ARRIVED) {   // after show(), so the step swap cannot overwrite it (B22)
            road.setText("Arrived");   // iOS "Arrived [Driving/Walking Navigation]"
            bannerArrow.setKind("arrival"); lanes.setLanes(null, (boolean[]) null); laneKey = "arrived";
            // iOS (simrc-0095): 'Parking · 100 ft to Pier 39' when the drive ends at a parking spot before the place — the
            // route then has iOS's ARRIVE_END_OF_NAVIGATION step ("Prepare to park your car"); the grey line is the
            // straight distance from the car to the place (walking part). Otherwise 'Arrived' + distance left on the route.
            boolean parking = false;
            for (NavRoute.Step x : s.route.steps) if (x.maneuver.contains("ARRIVE_END_OF_NAVIGATION")) { parking = true; break; }
            float toPlace = parking ? (float) NavEngine.hav(st.lat, st.lng, s.destLat, s.destLng) : (float) st.remaining;
            showArrival(parking ? "Parking" : "Arrived", formatDistance(toPlace) + " to " + s.destName);
        }
        overlay.update();
    }

    private static String failReasonText(String r) {
        if (r == null) return "";
        if (r.equals("precise")) return "To get turn-by-turn directions, allow this app to use your precise location.";   // iOS Precise_Location_Off_Message
        if (r.startsWith("HTTP 401")) return "This build has no route key.";
        if (r.startsWith("HTTP")) return "The route server answered " + r + ". Try again in a moment.";
        if (r.contains("Unknown") || r.contains("Connect") || r.contains("Timeout") || r.contains("Socket")) return "There’s a problem with the network. Wait a few moments, and try again.";
        return r;
    }

    /**
     * Live lanes (gap list "Full lane guidance at the right distance"): the step's lane set whose window [end, start]
     * (metres before the maneuver, from iOS's guidance events) holds the current distance; every lane that can do the
     * maneuver is lit, each lane shows its first arrow.
     */
    private void liveLanes() {
        // Rerouting cleanup must precede preview/route guards: lanes are a separate banner child.
        if (session != null && session.phase == NavSession.Phase.REROUTING) {   // compact 'Rerouting…' sign has no lanes
            if (!"reroute".equals(laneKey)) { laneKey = "reroute"; lanes.setLanes(null, (boolean[]) null); }
            return;
        }
        if (realSteps == null || step >= realSteps.size() || previewStep >= 0 || "arrived".equals(laneKey)) return;
        NavRoute.LaneSet use = null;
        for (NavRoute.LaneSet ls : realSteps.get(step).lanes)
            if (metersLeft <= ls.start && metersLeft >= ls.end && !ls.lanes.isEmpty()) { use = ls; break; }
        String key = use == null ? "" : step + ":" + use.start + ":" + use.end;
        if (key.equals(laneKey)) return;
        laneKey = key;
        if (use == null) { lanes.setLanes(null, null); return; }
        String[] kinds = new String[use.lanes.size()]; boolean[] lit = new boolean[kinds.length];
        // each lane shows its first arrow; iOS can draw several arrows per lane (LaneStrip draws one): STAND-IN
        for (int i = 0; i < kinds.length; i++) {
            NavRoute.Lane l = use.lanes.get(i);
            kinds[i] = l.arrows.isEmpty() ? "straight" : laneArrow(l.arrows.get(0));
            lit[i] = l.ok;
        }
        lanes.setLanes(kinds, lit);
        DiagLog.log("iosnav lanes step=" + step + " window=" + use.end + ".." + use.start + " lanes=" + kinds.length);
    }

    /** {title, text} of the navigation notification for this trip (NavService). */
    static String[] notificationText(NavSession s, Context ctx) {
        String dest = "To " + s.destName;
        switch (s.phase) {
            case LOCATING: return new String[]{dest, "Locating"};
            case LOADING: return new String[]{dest, "Getting directions…"};
            case FAILED: return new String[]{dest, "Directions Not Available"};
            case ARRIVED: return new String[]{s.destName, "Arrived"};
            case REROUTING: return new String[]{dest, "Rerouting…"};
            default: break;
        }
        if (s.route == null || s.status == null) return new String[]{dest, ""};
        if (s.secondsWithoutFix() >= 10) return new String[]{dest, "Locating"};   // GPS quiet: position is only projected (B32)
        NavRoute.Step st = s.route.steps.get(Math.max(0, Math.min(s.route.steps.size() - 1, s.status.step)));
        String what = !st.sign.isEmpty() ? st.sign : !st.names.isEmpty() ? st.names.get(0) : st.list;
        SharedPreferences p = ctx.getSharedPreferences("ios-nav-settings", Context.MODE_PRIVATE);
        String u = p.getString(KEY_DISTANCE_UNITS, "FromLocale");
        boolean km = u.equals("Metric") || (u.equals("FromLocale") && !java.util.Locale.getDefault().getCountry().matches("US|LR|MM|GB"));
        double m = s.status.toManeuver;
        String d = km ? (m < 1000 ? Math.round(m / 10) * 10 + " m" : String.format(java.util.Locale.US, "%.1f km", m / 1000))
                : (m * 3.28084 < 1000 ? Math.round(m * 3.28084 / 50) * 50 + " ft" : String.format(java.util.Locale.US, "%.1f mi", m / 1609.344));
        long eta = System.currentTimeMillis() + Math.round(s.status.remainingSec) * 1000L;
        String time = android.text.format.DateFormat.getTimeFormat(ctx).format(new java.util.Date(eta));
        String left = km ? String.format(java.util.Locale.US, "%.1f km", s.status.remaining / 1000) : String.format(java.util.Locale.US, "%.1f mi", s.status.remaining / 1609.344);
        return new String[]{d + " · " + what, "Arrive " + time + " · " + Math.max(1, Math.round(s.status.remainingSec / 60)) + " min · " + left};
    }

    // 100 ms demo clock: ~25 m/s simulated speed, next step when the distance reaches 0.
    private final Runnable tick = new Runnable() {
        @Override public void run() {
            if (!running) return;
            metersLeft -= 2.5f; tripMeters = Math.max(0, tripMeters - 2.5f);
            if (tripSeconds > 0 && Math.random() < 0.1) tripSeconds--;
            if (metersLeft <= 0) {
                if (realSteps != null && step == steps.size() - 1) { metersLeft = 0; show(); return; }   // arrived
                step = (step + 1) % steps.size();
                metersLeft = steps.get(step).meters;
                DiagLog.log("iosnav step=" + step + " arrow=" + steps.get(step).arrow);
            }
            show();
            ui.postDelayed(this, 100);
        }
    };

    /**
     * navEntryTransition — map -> nav, as iOS Maps does it (REA Maps 24B156, NOT a fade of the whole screen; user
     * 2026-12-04 "not fade"): ModeTransitionController.animateTransition (0x100765228) calls
     * applyTransitionWithProgress:0, then UIView animateWithDuration 0.45 s (default curve = ease-in-out) to progress 1.
     * OverlayContainerViewController.applyTransitionWithProgress:p (0x1005d0b64) sets
     *   overlayView.alpha = p                                  -> speed sign, floating buttons, road pill fade in
     *   topContentView.transform = translate(0, -(1-p) * maxY)  -> the sign slides down from above the screen top
     *   each visible card.transform = translate(0, (1-p) * containerHeight) -> the bottom tray rises from below.
     * Which Android view stands for overlayView / topContentView is INFERRED from the screen layout (not read from Maps).
     */
    private void enterTransition() {
        animate().cancel(); setAlpha(1f); setVisibility(VISIBLE);
        android.animation.ValueAnimator va = android.animation.ValueAnimator.ofFloat(0f, 1f);
        va.setDuration(IOS_NAV_ENTER_MS);
        va.setInterpolator(IOS_EASE_IN_OUT);
        va.addUpdateListener(a -> applyEnterProgress((float) a.getAnimatedValue()));
        applyEnterProgress(0f);
        // Run after layout so maxY / container height are real (the view may have just become visible).
        post(() -> { applyEnterProgress(0f); va.start(); DiagLog.log("iosnav enter transition start signMaxY=" + signTop.getBottom() + " h=" + getHeight()); });
    }

    private void applyEnterProgress(float p) {
        float q = 1f - p;
        signTop.setTranslationY(-q * signTop.getBottom());
        tray.setTranslationY(q * getHeight());
        speedSignView.setAlpha(p); buttonColumn.setAlpha(p); roadPill.setAlpha(p);
    }

    private void show() {
        DemoStep s = steps.get(step);
        if (shownStep != step) {
            // Next maneuver: banner content (arrow + text) changes inside the 0.25 s ease-in-out GroupAnimation.
            // The arrow itself is swapped, not morphed (GuidanceManeuverView -setManeuverArtwork: just redraws).
            boolean first = shownStep < 0;
            shownStep = step;
            Runnable swap = () -> {
                if (previewStep < 0) applySign(step);
                updateThenSign(step);
                if (listExpanded) rebuildStepList();
            };
            if (first) swap.run();
            else bannerContent.animate().alpha(0f).setDuration(IOS_ANIM_MS / 2).setInterpolator(IOS_EASE_IN_OUT).withEndAction(() -> {
                swap.run();
                bannerContent.animate().alpha(1f).setDuration(IOS_ANIM_MS / 2).setInterpolator(IOS_EASE_IN_OUT).start();
            }).start();
        }
        // 'Start on <road>' (GO capture ~1.0 s): one line with the start glyph, no distance
        boolean startSign = steps.get(previewStep >= 0 ? previewStep : step).arrow.equals("start");
        if (live && !stepsMode && previewStep < 0) liveSign(); else activeSign = null;
        NavRoute.SignEvent ev = activeSign;
        boolean hideDist = startSign || (ev != null && ev.title == null);   // iOS sign without a title has no distance line
        if (distance.getVisibility() != (hideDist ? GONE : VISIBLE)) distance.setVisibility(hideDist ? GONE : VISIBLE);
        float shownMeters = previewStep >= 0 ? steps.get(previewStep).meters : metersLeft;
        if (ev != null && "{valid_distance}".equals(ev.title)) shownMeters = Math.max(0f, metersLeft - ev.end);   // counts to the window's end
        distance.setText(stepsMode ? listDistance(shownMeters) : formatDistance(shownMeters));   // Steps shows '30 ft' exactly
        if (realSteps != null && !live) speakRealLines();   // iOS's own per-turn lines (live trips: NavPrompter speaks them)
        else if (step == 3 && !incidentShown) { incidentShown = true; showIncident(); }   // demo: one incident alert per run
        if (realSteps != null) { /* spoken above */ }
        else if (s.arrow.equals("reroute")) { if (spokenStep != step) { spokenStep = step; speak("Rerouting"); } }
        else if (spokenStep != step) { spokenStep = step; spokeNear = false; speak(farLine(s, metersLeft)); }
        else if (!spokeNear && metersLeft < 60) { spokeNear = true; speak(instruction(s.arrow, s.road)); }
        long eta = System.currentTimeMillis() + tripSeconds * 1000L;
        boolean h24 = android.text.format.DateFormat.is24HourFormat(getContext());
        setMetric(etaArrival, android.text.format.DateFormat.format(h24 ? "H:mm" : "h:mm", eta).toString());
        setMetric(etaLeft, String.valueOf(Math.max(1, tripSeconds / 60)));
        boolean km = isMetric();
        setMetric(etaDistance, String.format(java.util.Locale.US, "%.1f", tripMeters / (km ? 1000f : 1609.344f)));
        TextView unit = (TextView) ((LinearLayout) etaDistance.getParent()).getChildAt(1);
        if (!unit.getText().toString().equals(km ? "km" : "mi")) unit.setText(km ? "km" : "mi");
        boolean blank = s.arrow.equals("reroute") || (live && session != null && session.phase == NavSession.Phase.REROUTING);
        if (blank != metricsBlank) {   // iOS rerouting (simrc-0024): values become blank grey bars, unit words stay
            metricsBlank = blank;
            for (TextView v : new TextView[]{etaArrival, etaLeft, etaDistance}) blankMetric(v, blank);
            DiagLog.log("iosnav eta " + (blank ? "blank (rerouting)" : "values"));
        }
        if (live && !stepsMode) liveLanes();
        else if (!live) demoLanes();
        String cur = step == 0 ? (live ? steps.get(0).road : START_ROAD) : steps.get(step - 1).road;
        if (!cur.contentEquals(roadPill.getText())) roadPill.setText(cur);
    }

    /**
     * Real route: speak iOS's line for this step whose window [end, start] (metres before the maneuver) holds the
     * current distance; each line once. When several qualify, the one with the smallest start (most recent) wins.
     */
    private void speakRealLines() {
        NavRoute.Step rs = realSteps.get(step);
        NavRoute.Line pick = null;
        for (int i = 0; i < rs.spoken.size(); i++) {
            NavRoute.Line ln = rs.spoken.get(i);
            if (metersLeft > ln.start || metersLeft < ln.end || spokenLines.contains(step + ":" + i)) continue;
            if (pick == null || ln.start < pick.start) pick = ln;
        }
        if (pick == null) return;
        for (int i = 0; i < rs.spoken.size(); i++) if (rs.spoken.get(i).start >= pick.start) spokenLines.add(step + ":" + i);
        DiagLog.log("iosnav line step=" + step + " type=" + pick.type + " window=" + pick.end + ".." + pick.start + " at=" + Math.round(metersLeft));
        speak(lineText(pick));
    }

    /** Puts step idx's arrow, road, route shield and reroute state on the sign and lights its page dot. */
    private void applySign(int idx) {
        DemoStep s = steps.get(idx);
        boolean rerouting = s.arrow.equals("reroute") || (live && session != null && session.phase == NavSession.Phase.REROUTING);
        bannerContent.setVisibility(rerouting ? GONE : VISIBLE);
        rerouteRow.setVisibility(rerouting ? VISIBLE : GONE);
        updateRerouteNext(rerouting);
        if (!rerouting) { bannerArrow.setKind(s.arrow); road.setText(s.arrow.equals("start") ? "Start on " + s.road : s.road); }
        // Steps: iOS shows the maneuver sentence ('Turn left onto The Embarcadero', rc1 simrc-0033 MinorLabel)
        if (stepsMode && realSteps != null && idx < realSteps.size() && !realSteps.get(idx).sign.isEmpty()) road.setText(realSteps.get(idx).sign);
        if (live) {
            laneKey = null;   // live lanes follow the distance window, except for an explicitly previewed step
            if (previewStep >= 0 && !rerouting) lanes.setLanes(s.lanes, s.laneHighlight);
        } else demoLanes();
        java.util.regex.Matcher m = java.util.regex.Pattern.compile("\\b(?:US|I|CA|SR)-(\\d+)").matcher(s.road);
        if (m.find()) { shield.setText(m.group(1)); shield.setVisibility(VISIBLE); } else shield.setVisibility(GONE);
        signKey = null;
        if (live && !stepsMode && previewStep < 0 && !rerouting) liveSign();
    }

    /**
     * Live trips: iOS's own sign text for the current distance (GuidanceEvent.signGuidance via the relay), e.g. "Stay on
     * [I-280 shield] North" (simrc-0109) or "Merge onto [280] North". Valid windows are metres before the maneuver; when
     * several hold, the lowest stackRanking wins, then the smallest window (STAND-IN pick rule; iOS's not read). The
     * step's own text stays for the 'Start on …' sign and when no window holds. Hook NAV_SERVER_SIGNS (1 on, 0 off).
     */
    private void liveSign() {
        NavRoute.SignEvent pick = null;
        boolean rerouting = session != null && session.phase == NavSession.Phase.REROUTING;
        if (realSteps != null && step < realSteps.size() && step < steps.size() && !rerouting && !"arrived".equals(laneKey)
                && !steps.get(step).arrow.equals("start") && com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_SERVER_SIGNS", 1d) > 0) {
            for (NavRoute.SignEvent e : realSteps.get(step).signs) {
                boolean whole = e.start == 0 && e.end == 0;
                if (e.detail.isEmpty() || (!whole && (metersLeft > e.start || metersLeft < e.end))) continue;
                if (pick == null || e.rank < pick.rank || (e.rank == pick.rank && e.start - e.end < pick.start - pick.end)) pick = e;
            }
        }
        String key = pick == null ? null : step + ":" + pick.start + ":" + pick.end + ":" + pick.rank + ":" + pick.detail;
        boolean had = activeSign != null;
        activeSign = pick;
        if (java.util.Objects.equals(key, signKey)) return;
        signKey = key;
        DemoStep d = steps.get(Math.min(step, steps.size() - 1));
        if (pick == null) {   // back to the step's own text
            if (had) { road.setText(d.road); bannerArrow.setKind(d.arrow); }
            return;
        }
        road.setText(signText(pick));
        bannerArrow.setKind(pick.arrow.isEmpty() ? d.arrow : arrowFor(pick.arrow));
        if (!pick.shields.isEmpty()) shield.setVisibility(GONE);   // the shield is inside the text now
        DiagLog.log("iosnav sign step=" + step + " \"" + pick.detail + "\" window=" + pick.end + ".." + pick.start
                + " rank=" + pick.rank + " title=" + pick.title + " shields=" + pick.shields.size());
    }

    /** Sign detail with {tokens} replaced by drawn shields (unknown tokens dropped). */
    private CharSequence signText(NavRoute.SignEvent e) {
        android.text.SpannableStringBuilder b = new android.text.SpannableStringBuilder();
        java.util.regex.Matcher m = java.util.regex.Pattern.compile("\\{[A-Za-z0-9_]+\\}").matcher(e.detail);
        int at = 0;
        while (m.find()) {
            b.append(e.detail, at, m.start());
            String[] sh = e.shields.get(m.group());
            if (sh != null && !sh[0].isEmpty()) {
                int st = b.length();
                b.append(sh[0]);
                b.setSpan(new ShieldSpan(sh[0], sh[1]), st, b.length(), android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            }
            at = m.end();
        }
        b.append(e.detail, at, e.detail.length());
        return b;
    }

    /**
     * Route shield drawn inline in the sign text (simrc-0109 'Stay on [280] North'): Interstate (type 84000001) = blue
     * shield with a red top band and white number, US route (84000011) = white shield with black number, others = white
     * rounded box. Size ~1.2x the text height, centred on the line. STAND-IN shapes by eye (iOS VectorKit shield art
     * not extracted).
     */
    private final class ShieldSpan extends android.text.style.ReplacementSpan {
        private final String text, type;
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        ShieldSpan(String text, String type) { this.text = text; this.type = type; }
        private float h(Paint tp) { return tp.getTextSize() * 1.2f; }
        @Override public int getSize(Paint tp, CharSequence t, int s0, int e0, Paint.FontMetricsInt fm) {
            p.setTextSize(h(tp) * 0.55f); p.setTypeface(Typeface.DEFAULT_BOLD);
            return Math.round(Math.max(h(tp) * 0.95f, p.measureText(text) + h(tp) * 0.4f) + h(tp) * 0.3f);
        }
        @Override public void draw(Canvas c, CharSequence t, int s0, int e0, float x, int top, int y, int bottom, Paint tp) {
            float H = h(tp), W = getSize(tp, t, s0, e0, null) - H * 0.3f, l = x + H * 0.15f, r = l + W;
            Paint.FontMetrics fm = tp.getFontMetrics();
            float cy = y + (fm.ascent + fm.descent) / 2f, tt = cy - H / 2f, bb = cy + H / 2f;
            Path sh = new Path();
            boolean inter = type.equals("84000001"), us = type.equals("84000011");
            if (inter || us) {   // flat-ish top, sides bulge, point at the bottom
                sh.moveTo(l, tt + H * 0.08f);
                sh.quadTo((l + r) / 2f, tt - H * 0.06f, r, tt + H * 0.08f);
                sh.cubicTo(r + W * 0.06f, tt + H * 0.55f, (l + r) / 2f + W * 0.25f, bb - H * 0.05f, (l + r) / 2f, bb);
                sh.cubicTo((l + r) / 2f - W * 0.25f, bb - H * 0.05f, l - W * 0.06f, tt + H * 0.55f, l, tt + H * 0.08f);
                sh.close();
            } else sh.addRoundRect(l, tt + H * 0.08f, r, bb - H * 0.08f, H * 0.15f, H * 0.15f, Path.Direction.CW);
            p.setStyle(Paint.Style.FILL);
            p.setColor(inter ? 0xFF1E63D6 : 0xFFFFFFFF);
            c.drawPath(sh, p);
            if (inter) {   // red top band
                c.save(); c.clipPath(sh); p.setColor(0xFFE8343A); c.drawRect(l - W, tt - H, r + W, tt + H * 0.3f, p); c.restore();
            }
            p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(H * 0.06f);
            p.setColor(inter ? 0xFFFFFFFF : 0xFF1C1C1E);
            c.drawPath(sh, p);
            p.setStyle(Paint.Style.FILL); p.setTextSize(H * 0.55f); p.setTypeface(Typeface.DEFAULT_BOLD);
            p.setTextAlign(Paint.Align.CENTER); p.setColor(inter ? 0xFFFFFFFF : 0xFF1C1C1E);
            c.drawText(text, (l + r) / 2f, cy + (inter ? H * 0.12f : H * 0.05f) - (p.descent() + p.ascent()) / 2f, p);
        }
    }

    /** Rerouting: the value becomes a blank grey bar (~58 x 24 pt, simrc-0024), unit word stays. Hook NAV_ETA_BLANK_ALPHA. */
    private void blankMetric(TextView v, boolean blank) {
        v.animate().cancel(); v.setAlpha(1f);
        v.setTextColor(blank ? 0x00000000 : (isNight() ? NIGHT_LABEL : LABEL));
        if (!blank) { v.setBackground(null); return; }
        float a = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_ETA_BLANK_ALPHA", 0.07d);
        int ih = Math.max(0, (v.getWidth() - px(58)) / 2), iv = Math.max(0, (v.getHeight() - px(24)) / 2);
        v.setBackground(new android.graphics.drawable.InsetDrawable(round(applyAlpha(0xFF000000, a), 8, 8, 8, 8), ih, iv, ih, iv));
    }

    /** Map dim behind visible cards; follows the tray's own fade and clears when the step list hides it. */
    private void updateDim() {
        if (mapDim == null) return;
        float trayF = 0f;
        if (tray.isShown() && !arrivedShown && endRow.getVisibility() == VISIBLE && endRow.getHeight() > 0) {
            int others = tray.getPaddingTop() + tray.getPaddingBottom();
            for (int i = 0; i < tray.getChildCount(); i++) { View c = tray.getChildAt(i); if (c != endRow && c.getVisibility() != GONE) others += c.getHeight(); }
            float full = Math.max(trayFullH, endRow.getMeasuredHeight());
            trayF = tray.getAlpha() * Math.max(0f, Math.min(1f, (tray.getHeight() - others) / Math.max(1f, full)));
        }
        float voiceF = voiceSheet.getVisibility() == VISIBLE && voiceSheet.getHeight() > 0
                ? Math.max(0f, Math.min(1f, 1f - voiceSheet.getTranslationY() / voiceSheet.getHeight())) : 0f;
        float mapF = mapSheet.getVisibility() == VISIBLE && mapSheet.getHeight() > 0
                ? Math.max(0f, Math.min(1f, 1f - mapSheet.getTranslationY() / mapSheet.getHeight())) : 0f;
        float a = Math.max(trayF * (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_DIM_TRAY", 0.14d), Math.max(voiceF, mapF) * (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_DIM_VOICE", 0.2d));
        if (Math.abs(a - mapDim.getAlpha()) > 0.002f) mapDim.setAlpha(a);
    }

    private final Runnable endPreview = () -> { previewStep = -1; applySign(step); show(); };

    /** Swipe on the sign: show another step for 5 s, then go back to the live step. */
    private void previewSign(int idx) {
        previewStep = idx == step ? -1 : idx;
        ui.removeCallbacks(endPreview);
        bannerContent.animate().alpha(0f).setDuration(IOS_ANIM_MS / 2).setInterpolator(IOS_EASE_IN_OUT).withEndAction(() -> {
            applySign(idx);
            show();
            bannerContent.animate().alpha(1f).setDuration(IOS_ANIM_MS / 2).setInterpolator(IOS_EASE_IN_OUT).start();
        }).start();
        if (previewStep >= 0) ui.postDelayed(endPreview, 5000);
        DiagLog.log("iosnav sign swipe to step=" + idx);
    }

    /** One bottom-card column: value (~24 pt semibold, black) over a grey title (~17 pt); three share the width. */
    private TextView trayValue(Context ctx, LinearLayout row, String title) {
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setGravity(Gravity.CENTER_HORIZONTAL);
        // REA MapsDesign NavigationTray.Metrics section (0x216dec528 / 0x216ded9cc, iOS 26): value = Font.system(.title,
        // weight .semibold) = 28 pt, primary; unit = Font.system(.body, weight .semibold) = 17 pt, secondary
        // (CarPlay uses .subheadline / .caption2 medium). Row frame height 80, HStack spacing 8, horizontal padding 16.
        TextView value = label(ctx, 28, (android.os.Build.VERSION.SDK_INT >= 28 ? Typeface.create(Typeface.DEFAULT, 600, false) : Typeface.create("sans-serif-medium", Typeface.NORMAL)), LABEL);
        value.setGravity(Gravity.CENTER_HORIZONTAL);
        TextView t = label(ctx, 17, (android.os.Build.VERSION.SDK_INT >= 28 ? Typeface.create(Typeface.DEFAULT, 600, false) : Typeface.create("sans-serif-medium", Typeface.NORMAL)), SECONDARY_LABEL);
        t.setGravity(Gravity.CENTER_HORIZONTAL);
        t.setText(title);
        box.addView(value, new LinearLayout.LayoutParams(-1, -2));
        LinearLayout.LayoutParams tl = new LinearLayout.LayoutParams(-1, -2);
        tl.topMargin = 0;   // SwiftUI VStack default; legacy NavTrayMetrics value->title padding was -3
        box.addView(t, tl);
        row.addView(box, new LinearLayout.LayoutParams(0, -2, 1f));
        return value;
    }

    private String formatDistance(float meters) {
        String u = prefs.getString(KEY_DISTANCE_UNITS, "FromLocale");
        boolean metric = u.equals("Metric") || (u.equals("FromLocale")
                && !java.util.Locale.getDefault().getCountry().matches("US|LR|MM|GB"));
        // whole numbers from NAV_WHOLE_UNITS_FROM (10) up: iOS '36 mi' on the I-280 sign (simrc-0108..0119 count 36 -> 33),
        // '1.2 mi' / '0.4 mi' below. The exact iOS switch point is not read (STAND-IN 10).
        float whole = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_WHOLE_UNITS_FROM", 10d);
        if (metric) return meters < 1000 ? Math.max(10, Math.round(meters / 10f) * 10) + " m"
                : meters / 1000f >= whole ? Math.round(meters / 1000f) + " km"
                : String.format(java.util.Locale.US, "%.1f km", meters / 1000f);
        float feet = meters * 3.28084f;
        if (feet < 1000) return Math.max(50, Math.round(feet / 50f) * 50) + " ft";
        float mi = meters / 1609.344f;
        return mi >= whole ? Math.round(mi) + " mi" : String.format(java.util.Locale.US, "%.1f mi", mi);
    }

    private TextView label(Context ctx, float pt, Typeface tf, int color) {
        TextView v = new TextView(ctx);
        // pt -> dp, times the phone's font size setting (gap list "Accessible instruction sizing"), clamped so the fixed
        // iOS row heights still fit.
        float fs = Math.max(MIN_FONT_SCALE, Math.min(MAX_FONT_SCALE, ctx.getResources().getConfiguration().fontScale));
        v.setTextSize(TypedValue.COMPLEX_UNIT_DIP, pt * fs);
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

    /**
     * Frosted glass under the round buttons (user 2026-12-05 "and blur"): every UI frame, send the map the on-screen
     * circle and effective alpha of Overview / Audio / Recenter / Compass; GlassBlurPass blurs the map there on the GL
     * thread. Sent only when something changed (fades, moves, show/hide); empty when the nav screen is hidden.
     */
    void setGlassMap(NativeMapView map) {
        glassMap = map;
        getViewTreeObserver().addOnPreDrawListener(() -> {
            if (iosGlassLook() != appliedIosGlassLook) refreshGlassLook();
            updateBottomLayout(); updateDim(); publishGlass(); return true;
        });
    }

    /** Corner radius (px) of a glass surface: the sign uses the MapsDesign radius, others their background's corner. */
    private float glassCorner(View v) {
        if (v == signTop) return MD_SIGN_RADIUS * dp;
        if (v.getBackground() instanceof GradientDrawable) {
            float[] radii = ((GradientDrawable) v.getBackground()).getCornerRadii();
            return radii != null ? radii[0] : ((GradientDrawable) v.getBackground()).getCornerRadius();
        }
        return Math.min(v.getWidth(), v.getHeight()) / 2f;
    }

    private void publishGlass() {
        if (glassMap == null) return;
        // round buttons + the top sign (with the 'Then' row / open step list) + the bottom ETA card
        View[] views = {overviewButton, audioButton, mapButton, recenterPill, compass, signTop, tray};
        float[] out = new float[views.length * 6];
        int n = 0;
        if (isShown()) {
            glassMap.getLocationInWindow(glassMapLoc);
            for (View v : views) {
                if (v == null || !v.isShown() || v.getWidth() == 0) continue;
                float a = 1f;
                for (View p = v; p != null; p = p.getParent() instanceof View ? (View) p.getParent() : null) {
                    a *= p.getAlpha();
                    if (p == this) break;
                }
                if (a <= 0.01f) continue;
                v.getLocationInWindow(glassLoc);
                out[n++] = glassLoc[0] - glassMapLoc[0]; out[n++] = glassLoc[1] - glassMapLoc[1];
                float h = v.getHeight();
                if (v == signTop && listReveal >= 0) h = Math.min(h, listReveal);   // step list opening/closing: clip edge
                out[n++] = v.getWidth() * v.getScaleX(); out[n++] = h * v.getScaleY(); out[n++] = a;
                out[n++] = glassCorner(v);
            }
        }
        float[] r = java.util.Arrays.copyOf(out, n);
        if (java.util.Arrays.equals(r, glassSent)) return;
        if ((r.length == 0) != (glassSent.length == 0) || r.length != glassSent.length)
            DiagLog.log("iosnav glass regions=" + r.length / 6);
        glassSent = r;
        glassMap.setGlassRegions(r);
    }

    /**
     * Round map buttons (Overview, Audio, Recenter, Compass) are see-through glass with a soft shadow on iOS (user phone
     * screenshot of simrc-0025, 2026-12-05: the map shows through the button). Translucent white circle, live hooks
     * NAV_BUTTON_GLASS_ALPHA (classic 0.6, iOS Glass 0.7) and NAV_BUTTON_SHADOW_DP (4). Mode is read on every
     * drawable build; GlassBlurPass supplies an unboosted classic backdrop or the stronger iOS saturation.
     * iOS Liquid Glass refraction is not reproduced. Verification: source/javac; phone appearance unexercised.
     */
    private GradientDrawable glassButton() {
        float a = mapTune("NAV_BUTTON_GLASS_ALPHA", iosGlassLook() ? 0.7d : 0.6d);
        return round(applyAlpha(0xFFFFFFFF, a), 30, 30, 30, 30);
    }
    private float glassShadow() { return (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_BUTTON_SHADOW_DP", 4d) * dp; }

    private static int applyAlpha(int color, float a) { return (Math.round(Color.alpha(color) * a) << 24) | (color & 0xFFFFFF); }

    // ---------------------------------------------------------------------------------------------------------------
    // Steps mode + Details sheet
    // ---------------------------------------------------------------------------------------------------------------

    /** Switch the sign, tray and buttons between live guidance and Steps mode. */
    private void setStepsMode(boolean on) {
        if (stepsMode == on) return;
        stepsMode = on;
        if (on) closeMapSheet("steps");
        banner.setBackground(round(on ? STEPS_SIGN : signGlass(), MD_SIGN_RADIUS, MD_SIGN_RADIUS, MD_SIGN_RADIUS, MD_SIGN_RADIUS));
        stepsDots.setVisibility(on ? VISIBLE : GONE);
        signGrabberView.setVisibility(on ? GONE : VISIBLE);
        trayMetrics.setVisibility(on ? GONE : VISIBLE);
        stepsHeader.setVisibility(on ? VISIBLE : GONE);
        detailsGroup.setVisibility(on ? VISIBLE : GONE);
        actGroupRef.setVisibility(on ? GONE : VISIBLE);
        for (View v : new View[]{buttonColumn, roadPill}) v.setVisibility(on ? GONE : VISIBLE);   // rc1 simrc-0033: no side buttons
        if (on) { thenRow.setVisibility(GONE); lanes.setLanes(null, (boolean[]) null); }
        DiagLog.log("iosnav steps mode " + on);
    }

    /** Steps: go to step idx (clamped), redraw the sign and move the map to that maneuver. */
    private void stepsGo(int idx) {
        if (!stepsMode || session == null || session.route == null) return;
        stepsIdx = Math.max(0, Math.min(steps.size() - 1, idx));
        DiagLog.log("iosnav steps go " + stepsIdx + "/" + steps.size());
        onSession(session);
        frameStepsMap();
    }

    private void frameStepsMap() {
        if (overlay == null || session == null || session.route == null) return;
        java.util.List<NavRoute.Step> rs = session.route.steps;
        if (stepsIdx >= rs.size()) return;
        int at = rs.get(stepsIdx).endIndex;
        java.util.List<double[]> pl = session.route.polyline;
        if (at < 0 || at >= pl.size()) at = Math.min(pl.size() - 1, Math.max(0, at));
        if (pl.isEmpty()) return;
        overlay.frameStep(pl.get(at)[0], pl.get(at)[1]);
    }

    /** One 8 pt dot per step, 9 pt apart; current white, others grey (rc1 simrc-0037). */
    private void updateStepsDots() {
        int n = steps.size();
        if (stepsDots.getChildCount() != n) {
            stepsDots.removeAllViews();
            for (int i = 0; i < n; i++) {
                View dot = new View(getContext());
                LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(px(8), px(8));
                lp.leftMargin = lp.rightMargin = px(4.5f);
                stepsDots.addView(dot, lp);
            }
        }
        for (int i = 0; i < n; i++)
            stepsDots.getChildAt(i).setBackground(round(i == stepsIdx ? 0xFFFFFFFF : 0x66FFFFFF, 4, 4, 4, 4));
    }

    /** '14 min' / '1 hr 5 min' (route time under 'To <destination>'). */
    private static String minutesText(long sec) {
        long m = Math.max(1, Math.round(sec / 60.0));
        if (m < 60) return m + " min";
        return (m / 60) + " hr" + (m % 60 == 0 ? "" : " " + (m % 60) + " min");
    }

    /** Exact list distances as iOS writes them in Steps / Details: '0 ft', '30 ft', '110 ft', '350 ft', '1.4 mi'. */
    private String listDistance(float meters) {
        String u = prefs.getString(KEY_DISTANCE_UNITS, "FromLocale");
        boolean metric = u.equals("Metric") || (u.equals("FromLocale")
                && !java.util.Locale.getDefault().getCountry().matches("US|LR|MM|GB"));
        if (metric) return meters < 1000 ? Math.round(meters / 10f) * 10 + " m"
                : String.format(java.util.Locale.US, "%.1f km", meters / 1000f);
        float feet = meters * 3.28084f;
        if (feet < 1000) return Math.round(feet / 10f) * 10 + " ft";
        return String.format(java.util.Locale.US, "%.1f mi", meters / 1609.344f);
    }

    /**
     * detailsSheet — route Details (sim1 dark-08-tray-expanded): big 'Details' title + round X; one rounded group with the
     * start ('My Location' — iOS shows the start address, which we do not have), every step (arrow, distance bold,
     * sentence grey), the destination (pink pin), and a footer with blue 'Report an Issue' and 'Share'. Dark or light
     * with the phone. Closes with X, Back or a tap above it. STAND-IN: row metrics measured by eye from the screenshot.
     */
    private void openDetails() {
        if (session == null || session.route == null) return;
        Context ctx = getContext();
        boolean night = isNight();
        int sheetBg = night ? 0xFF1C1C1E : 0xFFF2F2F7, groupBg = night ? 0xFF2C2C2E : 0xFFFFFFFF;
        int ink = night ? 0xFFFFFFFF : LABEL, sub = night ? NIGHT_SECONDARY : SECONDARY_LABEL;
        if (detailsSheet == null) {
            detailsScrim = new View(ctx);
            detailsScrim.setBackgroundColor(0x33000000);
            detailsScrim.setVisibility(GONE);
            detailsScrim.setOnClickListener(v -> closeDetails("outside"));
            detailsScrim.setElevation(19 * dp);
            addView(detailsScrim, new FrameLayout.LayoutParams(-1, -1));
            detailsSheet = new LinearLayout(ctx);
            detailsSheet.setOrientation(LinearLayout.VERTICAL);
            detailsSheet.setElevation(20 * dp);
            detailsSheet.setClickable(true);
            detailsSheet.setVisibility(GONE);
            FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(-1, -1);
            lp.topMargin = px(70);
            addView(detailsSheet, lp);
        }
        detailsSheet.removeAllViews();
        detailsSheet.setBackground(round(sheetBg, 38, 38, 0, 0));
        detailsSheet.setPadding(px(16), px(20), px(16), 0);
        LinearLayout head = new LinearLayout(ctx);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.setPadding(px(4), 0, 0, px(18));
        TextView title = label(ctx, 34, Typeface.DEFAULT_BOLD, ink);
        title.setText("Details");
        head.addView(title, new LinearLayout.LayoutParams(0, -2, 1f));
        TextView x = label(ctx, 20, Typeface.DEFAULT, ink);   // round X button (44 pt)
        x.setText("✕"); x.setGravity(Gravity.CENTER);
        x.setBackground(round(night ? 0xFF2C2C2E : 0x14000000, 22, 22, 22, 22));
        x.setContentDescription("Close");
        x.setOnClickListener(v -> closeDetails("x"));
        head.addView(x, new LinearLayout.LayoutParams(px(44), px(44)));
        detailsSheet.addView(head, new LinearLayout.LayoutParams(-1, -2));
        android.widget.ScrollView scroll = new android.widget.ScrollView(ctx);
        detailsRows = new LinearLayout(ctx);
        detailsRows.setOrientation(LinearLayout.VERTICAL);
        detailsRows.setBackground(round(groupBg, 26, 26, 26, 26));
        scroll.addView(detailsRows);
        LinearLayout.LayoutParams sLp = new LinearLayout.LayoutParams(-1, 0, 1f);
        sLp.bottomMargin = px(24);
        detailsSheet.addView(scroll, sLp);
        NavIcon here = new NavIcon(ctx, "recenter");
        here.setInk(0xFFFFFFFF);
        here.setBackground(round(0xFF007AFF, 15, 15, 15, 15));
        detailsRow(here, "My Location", null, ink, sub, true);
        java.util.List<NavRoute.Step> rs = session.route.steps;
        for (int i = 0; i < rs.size() && i < steps.size(); i++) {
            NavRoute.Step r = rs.get(i);
            ArrowView a = new ArrowView(ctx, 30f, ink);
            a.setKind(steps.get(i).arrow);
            String text = !r.list.isEmpty() ? r.list : !r.sign.isEmpty() ? r.sign : instruction(steps.get(i).arrow, steps.get(i).road);
            detailsRow(a, listDistance((float) r.distanceMeters), text, ink, sub, true);
        }
        NavIcon pin = new NavIcon(ctx, "pin");
        detailsRow(pin, session.destName, null, ink, sub, true);
        LinearLayout foot = new LinearLayout(ctx);
        foot.setOrientation(LinearLayout.HORIZONTAL);
        foot.setPadding(px(16), px(14), px(16), px(16));
        TextView report = label(ctx, 20, Typeface.DEFAULT, 0xFF0A84FF);
        report.setText("Report an Issue");
        report.setOnClickListener(v -> {
            DiagLog.log("iosnav details report tapped");
            android.widget.Toast.makeText(getContext(), "Reports aren't sent from this test app", android.widget.Toast.LENGTH_SHORT).show();
        });
        foot.addView(report, new LinearLayout.LayoutParams(0, -2, 1f));
        TextView share = label(ctx, 20, Typeface.DEFAULT, 0xFF0A84FF);
        share.setText("Share");
        share.setOnClickListener(v -> shareRoute());
        foot.addView(share);
        detailsRows.addView(foot, new LinearLayout.LayoutParams(-1, -2));
        fade(detailsScrim, true);
        detailsSheet.setTranslationY(getHeight() * 0.3f);
        detailsSheet.setAlpha(0f);
        detailsSheet.setVisibility(VISIBLE);
        detailsSheet.animate().translationY(0).alpha(1f).setDuration(IOS_CARD_MS).setInterpolator(IOS_CARD_CURVE).start();
        DiagLog.log("iosnav details open rows=" + rs.size());
    }

    /** One Details row: 48 pt icon column, bold title, optional grey second line, inset hairline under it. */
    private void detailsRow(View icon, String title, String second, int ink, int sub, boolean hairline) {
        Context ctx = getContext();
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(px(14), px(14), px(16), px(14));
        row.addView(icon, new LinearLayout.LayoutParams(px(30), px(30)));
        LinearLayout text = new LinearLayout(ctx);
        text.setOrientation(LinearLayout.VERTICAL);
        TextView t = label(ctx, 20, Typeface.DEFAULT_BOLD, ink);
        t.setText(title);
        text.addView(t);
        if (second != null) { TextView s2 = label(ctx, 20, Typeface.DEFAULT, sub); s2.setText(second); text.addView(s2); }
        LinearLayout.LayoutParams tl = new LinearLayout.LayoutParams(0, -2, 1f);
        tl.leftMargin = px(28);
        row.addView(text, tl);
        detailsRows.addView(row, new LinearLayout.LayoutParams(-1, -2));
        if (hairline) {
            View h = new View(ctx);
            h.setBackgroundColor(isNight() ? 0x33FFFFFF : 0x26000000);
            LinearLayout.LayoutParams hl = new LinearLayout.LayoutParams(-1, Math.max(1, Math.round(0.5f * dp)));
            hl.leftMargin = px(72);
            detailsRows.addView(h, hl);
        }
    }

    private void closeDetails(String reason) {
        if (detailsSheet == null || detailsSheet.getVisibility() != VISIBLE) return;
        fade(detailsScrim, false);
        detailsSheet.animate().translationY(getHeight() * 0.3f).alpha(0f).setDuration(IOS_CARD_MS).setInterpolator(IOS_CARD_CURVE)
                .withEndAction(() -> detailsSheet.setVisibility(GONE)).start();
        DiagLog.log("iosnav details close (" + reason + ")");
    }

    /** Share: the route as plain text (destination + each step) through the Android share sheet. */
    private void shareRoute() {
        if (session == null || session.route == null) return;
        StringBuilder b = new StringBuilder("Directions to ").append(session.destName).append('\n');
        for (NavRoute.Step r : session.route.steps)
            b.append(listDistance((float) r.distanceMeters)).append(" — ").append(!r.list.isEmpty() ? r.list : r.sign).append('\n');
        android.content.Intent send = new android.content.Intent(android.content.Intent.ACTION_SEND);
        send.setType("text/plain");
        send.putExtra(android.content.Intent.EXTRA_TEXT, b.toString());
        getContext().startActivity(android.content.Intent.createChooser(send, "Share").addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK));
        DiagLog.log("iosnav details share");
    }

    /** "Then" row background: glass + quinary layer; bottom corners round, or square when the step list hangs below it. */
    private android.graphics.drawable.Drawable thenBackground(boolean roundBottom) {
        float r = roundBottom ? MD_SIGN_RADIUS : 0;
        return new android.graphics.drawable.LayerDrawable(new android.graphics.drawable.Drawable[]{
                round(signGlass(), 0, 0, r, r), round(0x14FFFFFF, 0, 0, r, r)});
    }

    /**
     * Step-list reveal (user 2026-12-05: "make it smoother", "keep the bottom corners round"; iOS simrc-0048 = one
     * continuous rounded panel). While the list opens/closes the whole sign is clipped to ONE rounded rect whose bottom
     * edge is listReveal px from its top: the list is laid out once at full height and only the clip edge moves (no
     * per-frame relayout of the scroll list), so the bottom corners stay round at every frame. -1 = no clip.
     */
    private int listReveal = -1;
    private final android.view.ViewOutlineProvider revealOutline = new android.view.ViewOutlineProvider() {
        @Override public void getOutline(View v, android.graphics.Outline o) {
            int h = listReveal < 0 ? v.getHeight() : Math.min(v.getHeight(), listReveal);
            o.setRoundRect(0, 0, v.getWidth(), Math.max(1, h), MD_SIGN_RADIUS * dp);
        }
    };

    /** Tap on the sign: expand/collapse the MapsDesign ManeuverList (every step as its own rounded sign). */
    private void toggleStepList() {
        listExpanded = !listExpanded;
        final boolean open = listExpanded;
        int target = 0;
        if (open) {
            rebuildStepList();
            // panel bottom 51 pt above the screen bottom (simrc-0048: panel ends at y 823 of 874 pt)
            int h = getHeight() - signTop.getTop() - banner.getHeight() - (thenRow.getVisibility() == VISIBLE ? thenRow.getHeight() : 0) - px(51);
            target = Math.max(px(120), h);
        }
        if (listAnim != null) listAnim.cancel();
        final int base = banner.getHeight() + (thenRow.getVisibility() == VISIBLE ? thenRow.getHeight() : 0);
        int from = listReveal >= 0 ? listReveal : (listPanel.getVisibility() == VISIBLE ? base + listPanel.getHeight() : base);
        // Open: the sign is lifted above tray / road pill / buttons / speed sign (translationZ), which fade out UNDER the
        // growing panel. Close: the panel slides back up (height -> 0) on the same MapsDesign curve; only after that do
        // they fade back in. (User phone 2026-12-05: the panel vanished instead of sliding up — a ChangeBounds transition
        // does not animate a view that goes GONE — and the controls, higher in elevation, faded in OVER it.)
        signTop.setTranslationZ(px(12));
        if (!signTop.getClipToOutline()) { signTop.setOutlineProvider(revealOutline); signTop.setClipToOutline(true); }
        if (open) {
            for (View v : new View[]{tray, roadPill, buttonColumn}) fade(v, false);
            if (!live) fade(speedSignView, false);
            signGrabberView.setVisibility(INVISIBLE);
            banner.setBackground(round(signGlass(), MD_SIGN_RADIUS, MD_SIGN_RADIUS, 0, 0));
            thenRow.setBackground(thenBackground(false));
            setListHeight(target);                       // laid out once at full height; only the clip edge moves
            listPanel.setVisibility(VISIBLE);
            ((android.widget.ScrollView) listPanel.getChildAt(0)).scrollTo(0, 0);   // list starts at its first row
            listReveal = from; signTop.invalidateOutline();
        }
        listAnim = android.animation.ValueAnimator.ofInt(from, open ? base + target : base);
        listAnim.setDuration(MD_SIGN_MS);
        listAnim.setInterpolator(MD_SIGN_CURVE);
        listAnim.addUpdateListener(an -> { listReveal = (Integer) an.getAnimatedValue(); signTop.invalidateOutline(); });
        listAnim.addListener(new android.animation.AnimatorListenerAdapter() {
            private boolean cancelled;
            @Override public void onAnimationCancel(android.animation.Animator an) { cancelled = true; }
            @Override public void onAnimationEnd(android.animation.Animator an) {
                if (cancelled || open) return;
                listPanel.setVisibility(GONE);
                listReveal = -1;
                signTop.setClipToOutline(false);
                signTop.setOutlineProvider(android.view.ViewOutlineProvider.BACKGROUND);
                thenRow.setBackground(thenBackground(true));
                signTop.setTranslationZ(0f);
                signGrabberView.setVisibility(VISIBLE);
                boolean square = thenRow.getVisibility() == VISIBLE;
                banner.setBackground(round(signGlass(), MD_SIGN_RADIUS, MD_SIGN_RADIUS, square ? 0 : MD_SIGN_RADIUS, square ? 0 : MD_SIGN_RADIUS));
                fade(tray, true);
                if (!arrivedShown) {   // at arrival the road pill and buttons stay hidden (showArrival)
                    fade(roadPill, true); fade(buttonColumn, true);
                    if (!live) fade(speedSignView, true);
                }
            }
        });
        listAnim.start();
        DiagLog.log(listExpanded ? "iosnav [ManeuverList] Expand route steps" : "iosnav [ManeuverList] Collapse route steps");
    }

    /** Height of the open step panel (animated by toggleStepList). */
    private void setListHeight(int h) {
        android.view.ViewGroup.LayoutParams lp = listPanel.getLayoutParams();
        lp.height = h;
        listPanel.setLayoutParams(lp);
    }

    private void rebuildStepList() {
        stepList.removeAllViews();
        Context ctx = getContext();
        for (int i = 0; i < steps.size(); i++) {
            DemoStep d = steps.get(i);
            LinearLayout row = new LinearLayout(ctx);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setBackground(round(signGlass(), MD_SIGN_RADIUS, MD_SIGN_RADIUS, MD_SIGN_RADIUS, MD_SIGN_RADIUS));
            row.setPadding(px(MD_SIGN_PAD_H), px(16), px(MD_SIGN_PAD_H), px(16));   // vertical STAND-IN (list rows)
            ArrowView a = new ArrowView(ctx, 58f, SIGN_TEXT);
            a.setKind(d.arrow);
            row.addView(a, new LinearLayout.LayoutParams(px(48), px(58)));
            TextView t = label(ctx, 24, Typeface.create("sans-serif-medium", Typeface.NORMAL), SIGN_TEXT);
            t.setText(formatDistance(d.meters) + "\n" + d.road);
            LinearLayout.LayoutParams tl = new LinearLayout.LayoutParams(0, -2, 1f);
            tl.leftMargin = px(MD_SIGN_SPACING);
            row.addView(t, tl);
            row.setAlpha(i < step ? MD_COMPLETED_ALPHA : 1f);   // isCompleted -> opacity 0.33
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2);
            lp.topMargin = px(MD_LIST_SPACING);
            stepList.addView(row, lp);
        }
    }

    /**
     * "Then" sign: shown when the step after this one comes soon (STAND-IN rule — iOS shows it when the
     * guidance sign info carries a secondary sign; that rule lives in navd, not extracted). The main sign's
     * bottom corners go square while it is attached.
     * REROUTING suppresses it immediately, including deferred swaps; phase recovery reevaluates the same step.
     */
    private void updateThenSign(int stepIdx) {
        DemoStep next = stepIdx + 1 < steps.size() ? steps.get(stepIdx + 1) : null;
        boolean rerouting = live && session != null && session.phase == NavSession.Phase.REROUTING;
        boolean show = !rerouting && !stepsMode && next != null && !next.arrow.equals("reroute") && next.meters <= 300;
        if (rerouting) {
            thenRow.animate().cancel(); thenRow.setVisibility(GONE);
            banner.setBackground(round(signGlass(), MD_SIGN_RADIUS, MD_SIGN_RADIUS, listExpanded ? 0 : MD_SIGN_RADIUS, listExpanded ? 0 : MD_SIGN_RADIUS));
            return;
        }
        if (show) { thenArrow.setKind(next.arrow); thenText.setText("Then"); }
        boolean was = thenRow.getVisibility() == VISIBLE;
        if (show == was) return;
        banner.setBackground(show || listExpanded ? round(signGlass(), MD_SIGN_RADIUS, MD_SIGN_RADIUS, 0, 0)
                : round(signGlass(), MD_SIGN_RADIUS, MD_SIGN_RADIUS, MD_SIGN_RADIUS, MD_SIGN_RADIUS));
        thenRow.animate().cancel();
        if (thenHeightAnim != null) thenHeightAnim.cancel();
        // The row's real layout height animates too (user 2026-12-07 video: the old fade kept the full height until the
        // end, so the sign's frosted backdrop stayed tall and the compass/buttons jumped up in one frame). The sign stack
        // now shrinks/grows every frame, so publishGlass and the signStack layout listener move with it on the same curve.
        final LinearLayout.LayoutParams tlp = (LinearLayout.LayoutParams) thenRow.getLayoutParams();
        int from, to;
        if (show) {
            thenRow.setVisibility(VISIBLE); thenRow.setAlpha(0f); thenRow.setScaleX(0.5f); thenRow.setScaleY(0.5f);
            int w = signTop.getWidth();
            thenRow.measure(w > 0 ? MeasureSpec.makeMeasureSpec(w, MeasureSpec.EXACTLY) : MeasureSpec.UNSPECIFIED,
                    MeasureSpec.UNSPECIFIED);
            from = 0; to = thenRow.getMeasuredHeight();
            thenRow.animate().alpha(1f).scaleX(1f).scaleY(1f).setDuration(MD_SIGN_MS).setInterpolator(MD_SIGN_CURVE).start();
        } else {
            from = thenRow.getHeight(); to = 0;
            thenRow.animate().alpha(0f).scaleX(0.5f).scaleY(0.5f).setDuration(MD_SIGN_MS).setInterpolator(MD_SIGN_CURVE).start();
        }
        tlp.height = from; thenRow.setLayoutParams(tlp);
        thenHeightAnim = android.animation.ValueAnimator.ofInt(from, to);
        thenHeightAnim.setDuration(MD_SIGN_MS);
        thenHeightAnim.setInterpolator(MD_SIGN_CURVE);
        thenHeightAnim.addUpdateListener(a -> { tlp.height = (int) a.getAnimatedValue(); thenRow.setLayoutParams(tlp); });
        thenHeightAnim.addListener(new android.animation.AnimatorListenerAdapter() {
            boolean canceled;
            @Override public void onAnimationCancel(android.animation.Animator a) { canceled = true; }
            @Override public void onAnimationEnd(android.animation.Animator a) {
                if (canceled) return;
                if (!show) thenRow.setVisibility(GONE);
                tlp.height = LinearLayout.LayoutParams.WRAP_CONTENT; thenRow.setLayoutParams(tlp);
            }
        });
        thenHeightAnim.start();
        DiagLog.log("iosnav then-sign " + (show ? "show " + next.arrow : "hide"));
    }

    /** Purpose/Visual: demo lane arrows appear near the turn, or for the explicitly previewed step.
     * Invocation: applySign and every demo show/tick. Contract: NAV_DEMO_LANES_M defaults to 300 metres;
     * step/state caching avoids per-tick relayout; live trips retain server distance windows.
     * Verification: source/javac only; demo/preview taps unexercised. */
    private void demoLanes() {
        int idx = previewStep >= 0 ? previewStep : step;
        DemoStep s = steps.get(idx);
        boolean show = !s.arrow.equals("reroute") && s.lanes != null && s.lanes.length > 0
                && (previewStep >= 0 || metersLeft <= mapTune("NAV_DEMO_LANES_M", 300));
        if (idx == demoLaneStep && show == demoLanesShown) return;
        demoLaneStep = idx; demoLanesShown = show;
        lanes.setLanes(show ? s.lanes : null, s.laneHighlight);
        DiagLog.log("iosnav demo lanes " + (show ? "on" : "off") + " step=" + idx);
    }

    /** Metric value change: easeInOut 0.33 s (numericText transition stand-in: quick fade of the new digits). */
    private static void setMetric(TextView v, String value) {
        if (value.contentEquals(v.getText())) return;
        v.setText(value);
        v.setAlpha(0.4f);
        v.animate().alpha(1f).setDuration(MD_METRIC_MS).setInterpolator(IOS_EASE_IN_OUT).start();
    }

    /** maneuverArrow — the big white turn arrow on the dark sign (MapKit outline). */
    private final class ArrowView extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final float refPt; private String kind = "straight"; private Path cached; private int cw, ch;
        ArrowView(Context c, float refPt, int color) { super(c); this.refPt = refPt; paint.setColor(color); }
        void setKind(String k) { if (!k.equals(kind)) { kind = k; cached = null; invalidate(); } }
        @Override protected void onDraw(Canvas c) {
            if (kind.equals("start")) { drawStart(c); return; }
            if (cached == null || cw != getWidth() || ch != getHeight()) {
                cw = getWidth(); ch = getHeight();
                cached = arrows.fitCentered(kind, refPt * dp, cw, ch);
            }
            if (cached != null) c.drawPath(cached, paint);
        }
        /**
         * 'Start on …' glyph (GO capture ~1.0 s): a ring with a dot (the start point) and an arrow rising from it.
         * STAND-IN shape drawn by eye (iOS's start artwork not extracted).
         */
        private void drawStart(Canvas c) {
            float s = Math.min(getWidth(), getHeight()) * 0.9f, cx = getWidth() / 2f, top = (getHeight() - s) / 2f;
            float r = s * 0.17f, cy = top + s - r - s * 0.04f;
            paint.setStyle(Paint.Style.STROKE); paint.setStrokeWidth(s * 0.07f);
            c.drawCircle(cx, cy, r, paint);
            paint.setStyle(Paint.Style.FILL);
            c.drawCircle(cx, cy, r * 0.42f, paint);
            c.drawRect(cx - s * 0.045f, top + s * 0.3f, cx + s * 0.045f, cy - r - s * 0.06f, paint);
            Path h = new Path(); h.moveTo(cx, top); h.lineTo(cx + s * 0.22f, top + s * 0.32f); h.lineTo(cx - s * 0.22f, top + s * 0.32f); h.close();
            c.drawPath(h, paint);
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
        private String[] laneKinds; private boolean[] lit;
        LaneStrip(Context c) {
            super(c);
            on.setColor(SIGN_TEXT);
            off.setColor(SIGN_TEXT);
            off.setAlpha(90);   // dimmed lanes (SignStyle dimmed colour on light signs; on the dark glass sign: faded white)
        }
        /** Demo: one lit lane by index. */
        void setLanes(String[] l, int h) {
            boolean[] on = null;
            if (l != null) { on = new boolean[l.length]; if (h >= 0 && h < l.length) on[h] = true; }
            setLanes(l, on);
        }
        /** Live: every lane that can do the maneuver is lit (iOS lights all of them). */
        void setLanes(String[] l, boolean[] on) {
            laneKinds = l; lit = on;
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
            int layer = c.saveLayer(0, 0, getWidth(), getHeight(), null);
            for (int i = 0; i < laneKinds.length; i++) {
                Path p = arrows.fitCentered(laneKinds[i], 25 * dp, laneW, getHeight());
                if (p == null) continue;
                c.save(); c.translate(i * laneW, 0);
                c.drawPath(p, lit != null && i < lit.length && lit[i] ? on : off);
                c.restore();
            }
            // edge fade: alpha 0 -> 1 across the outer half of the first and last lane (REA start/end 0.5)
            android.graphics.Paint fade = new android.graphics.Paint();
            fade.setXfermode(new android.graphics.PorterDuffXfermode(android.graphics.PorterDuff.Mode.DST_IN));
            float f = laneW * 0.5f / getWidth();
            fade.setShader(new android.graphics.LinearGradient(0, 0, getWidth(), 0, new int[]{0, 0xFF000000, 0xFF000000, 0},
                    new float[]{0f, Math.min(0.5f, f), Math.max(0.5f, 1f - f), 1f}, android.graphics.Shader.TileMode.CLAMP));
            c.drawRect(0, 0, getWidth(), getHeight(), fade);
            c.restoreToCount(layer);
        }
    }

    /**
     * NavIcon — white 60 pt round floating button with a black drawn symbol (iOS uses SF Symbols, not on Android;
     * shapes drawn to match the user's iOS screenshot): "route" = two dots joined by an S curve (overview),
     * "audio0/1/2" = speaker with two waves / with a small warning triangle (alerts only) / slashed (muted),
     * "report" = filled speech bubble with a white "!".
     */
    private final class NavIcon extends View {
        private final Paint ink = new Paint(Paint.ANTI_ALIAS_FLAG);
        private String kind;
        private int inkColor = LABEL;
        NavIcon(Context c, String kind) { super(c); this.kind = kind; ink.setColor(LABEL); }
        void setInk(int color) { inkColor = color; ink.setColor(color); invalidate(); }
        void setKind(String k) { if (!k.equals(kind)) { kind = k; invalidate(); } }
        @Override protected void onDraw(Canvas c) {
            float w = getWidth(), h = getHeight(), u = Math.min(w, h) / 60f;   // 1 unit = 1 pt of the 60 pt button
            c.save(); c.translate((w - 60 * u) / 2, (h - 60 * u) / 2); c.scale(u, u);
            ink.setStyle(Paint.Style.FILL); ink.setStrokeCap(Paint.Cap.ROUND); ink.setStrokeJoin(Paint.Join.ROUND);
            switch (kind) {
                // Purpose/Visual: Map button layers, folded Standard map, Satellite globe, 3D cube and glass shine.
                // Invocation: Map controls. Contract: same ink/stroke style; geometry is live-tunable.
                // Verification: javac/source only, actual glyph appearance unexercised.
                case "layers": case "mapstd": case "globe": case "cube": case "glass": {
                    float cx = mapTune("NAV_MAP_GLYPH_CENTER_X", 30), cy = mapTune("NAV_MAP_GLYPH_CENTER_Y", 30);
                    float rx = mapTune("NAV_MAP_GLYPH_RADIUS_X", 14), ry = mapTune("NAV_MAP_GLYPH_RADIUS_Y", 14);
                    ink.setStyle(Paint.Style.STROKE); ink.setStrokeWidth(mapTune("NAV_MAP_GLYPH_STROKE_PT", 2.6));
                    Path p = new Path();
                    if (kind.equals("layers")) {
                        float rise = mapTune("NAV_MAP_LAYERS_RISE_PT", 7), gap = mapTune("NAV_MAP_LAYERS_GAP_PT", 7);
                        p.moveTo(cx, cy - rise - gap); p.lineTo(cx + rx, cy - gap); p.lineTo(cx, cy + rise - gap); p.lineTo(cx - rx, cy - gap); p.close();
                        for (int i = 0; i < 2; i++) { float y = cy + i * gap; p.moveTo(cx - rx, y); p.lineTo(cx, y + rise); p.lineTo(cx + rx, y); }
                    } else if (kind.equals("mapstd")) {
                        float fold = mapTune("NAV_MAP_FOLD_OFFSET_PT", 5), x = rx / 3;
                        p.moveTo(cx - rx, cy - ry + fold); p.lineTo(cx - x, cy - ry); p.lineTo(cx + x, cy - ry + fold); p.lineTo(cx + rx, cy - ry);
                        p.lineTo(cx + rx, cy + ry - fold); p.lineTo(cx + x, cy + ry); p.lineTo(cx - x, cy + ry - fold); p.lineTo(cx - rx, cy + ry); p.close();
                        p.moveTo(cx - x, cy - ry); p.lineTo(cx - x, cy + ry - fold); p.moveTo(cx + x, cy - ry + fold); p.lineTo(cx + x, cy + ry);
                    } else if (kind.equals("globe")) {
                        c.drawOval(cx - rx, cy - ry, cx + rx, cy + ry, ink);
                        float meridian = mapTune("NAV_MAP_GLOBE_MERIDIAN_PT", 6);
                        c.drawOval(cx - meridian, cy - ry, cx + meridian, cy + ry, ink); c.drawLine(cx - rx, cy, cx + rx, cy, ink);
                    } else if (kind.equals("glass")) {
                        float radius = mapTune("NAV_MAP_GLASS_RADIUS_PT", 4), shine = mapTune("NAV_MAP_GLASS_SHINE_PT", 6);
                        c.drawRoundRect(cx - rx, cy - ry, cx + rx, cy + ry, radius, radius, ink);
                        p.moveTo(cx - shine, cy + shine); p.lineTo(cx + shine, cy - shine);
                    } else {
                        float top = mapTune("NAV_MAP_CUBE_TOP_PT", 7);
                        p.moveTo(cx, cy - ry); p.lineTo(cx + rx, cy - top); p.lineTo(cx + rx, cy + top); p.lineTo(cx, cy + ry);
                        p.lineTo(cx - rx, cy + top); p.lineTo(cx - rx, cy - top); p.close();
                        p.moveTo(cx - rx, cy - top); p.lineTo(cx, cy); p.lineTo(cx + rx, cy - top); p.moveTo(cx, cy); p.lineTo(cx, cy + ry);
                    }
                    c.drawPath(p, ink); break;
                }
                case "route": {
                    ink.setStyle(Paint.Style.STROKE); ink.setStrokeWidth(2.6f);
                    c.drawCircle(21, 19, 3.2f, ink);
                    Path p = new Path(); p.moveTo(23, 22); p.cubicTo(30, 30, 26, 34, 33, 37); p.cubicTo(37, 39, 38, 40, 39, 41);
                    c.drawPath(p, ink);
                    ink.setStyle(Paint.Style.FILL); c.drawCircle(40, 42, 4.2f, ink);
                    break;
                }
                case "report": {
                    Path b = new Path(); b.addRoundRect(17, 18, 43, 37, 5, 5, Path.Direction.CW);
                    b.moveTo(22, 36); b.lineTo(22, 43); b.lineTo(29, 36); b.close();
                    c.drawPath(b, ink);
                    ink.setColor(inkColor == LABEL ? 0xFFFFFFFF : 0xFF2C2C2E); c.drawRoundRect(28.6f, 21.5f, 31.4f, 30, 1.4f, 1.4f, ink); c.drawCircle(30, 33.2f, 1.6f, ink);
                    ink.setColor(inkColor);
                    break;
                }
                case "list": {   // 'Details' row: three dots + three bars (SF list.bullet). STAND-IN drawing.
                    for (int i = 0; i < 3; i++) {
                        float y = 21 + i * 9;
                        c.drawCircle(18, y, 2.2f, ink);
                        c.drawRoundRect(24, y - 1.5f, 43, y + 1.5f, 1.5f, 1.5f, ink);
                    }
                    break;
                }
                case "pin": {   // destination: pink disc with a white map pin (sim1 dark-08). STAND-IN drawing.
                    ink.setColor(0xFFE8386A); c.drawCircle(30, 30, 24, ink);
                    ink.setColor(0xFFFFFFFF); c.drawCircle(30, 25, 6, ink); c.drawRoundRect(28.6f, 27, 31.4f, 40, 1.4f, 1.4f, ink);
                    ink.setColor(inkColor);
                    break;
                }
                case "tbt": {   // 'Turn-by-Turn Mode' (simrc-0027): short bar above a filled navigation arrowhead. STAND-IN glyph.
                    ink.setStyle(Paint.Style.STROKE); ink.setStrokeWidth(2.6f);
                    c.drawLine(30, 14, 30, 21, ink);
                    ink.setStyle(Paint.Style.FILL);
                    Path a = new Path(); a.moveTo(30, 24); a.lineTo(40, 46); a.lineTo(30, 40); a.lineTo(20, 46); a.close();
                    c.drawPath(a, ink);
                    break;
                }
                case "recenter": {   // 'Recenter': filled navigation arrow pointing up-right. STAND-IN glyph.
                    Path a = new Path(); a.moveTo(42, 17); a.lineTo(33, 43); a.lineTo(29, 31); a.lineTo(17, 27); a.close();
                    c.drawPath(a, ink);
                    break;
                }
                case "wave0": case "wave1": case "wave2": {   // volume rows Softer / Normal / Louder: waveform bars (simrc-0070)
                    ink.setStyle(Paint.Style.STROKE); ink.setStrokeWidth(2.6f);
                    float sc = kind.equals("wave0") ? 0.45f : kind.equals("wave1") ? 0.72f : 1f;
                    float[] hs = {6, 12, 20, 14, 20, 12, 6};
                    for (int i = 0; i < hs.length; i++) { float x = 20.4f + i * 3.2f, hh = hs[i] * sc; c.drawLine(x, 30 - hh / 2, x, 30 + hh / 2, ink); }
                    break;
                }
                default: {   // audio0 / audio1 / audio2
                    Path sp = new Path(); sp.moveTo(17, 26); sp.lineTo(22, 26); sp.lineTo(29, 20); sp.lineTo(29, 40); sp.lineTo(22, 34);
                    sp.lineTo(17, 34); sp.close(); c.drawPath(sp, ink);
                    ink.setStyle(Paint.Style.STROKE); ink.setStrokeWidth(2.4f);
                    if (kind.equals("audio0")) {
                        c.drawArc(26, 24, 36, 36, -50, 100, false, ink);
                        c.drawArc(25, 19, 43, 41, -50, 100, false, ink);
                    } else if (kind.equals("audio1")) {
                        ink.setStyle(Paint.Style.FILL);
                        Path t = new Path(); t.moveTo(38, 23); t.lineTo(45, 37); t.lineTo(31, 37); t.close(); c.drawPath(t, ink);
                        ink.setColor(inkColor == LABEL ? 0xFFFFFFFF : 0xFF2C2C2E); c.drawRect(37.3f, 27.5f, 38.7f, 32.5f, ink); c.drawCircle(38, 34.6f, 0.9f, ink);
                        ink.setColor(inkColor);
                    } else {
                        c.drawLine(16, 18, 44, 42, ink);
                    }
                }
            }
            c.restore();
        }
    }

    /**
     * compass — tick ring that turns with the map (north = red mark), the letter of the direction at the top of the screen
     * in the middle (simrc-0025 shows "W"). 8 letters N/NE/E/…: STAND-IN (iOS letter set not read). Bearing from the map.
     */
    private final class CompassView extends View {
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final String[] dirs = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
        CompassView(Context c) { super(c); p.setTextAlign(Paint.Align.CENTER); p.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL)); }
        @Override protected void onDraw(Canvas c) {
            float w = getWidth(), h = getHeight(), cx = w / 2, cy = h / 2, r = Math.min(w, h) / 2 - 6 * dp;
            double b = overlay != null ? overlay.bearingDeg() : 0;   // map direction at the top of the screen, degrees
            int ink = isNight() ? NIGHT_LABEL : LABEL;
            c.save(); c.rotate((float) -b, cx, cy);   // screen angle of north = -bearing (NavMapOverlay.drawCar)
            p.setStyle(Paint.Style.STROKE); p.setStrokeCap(Paint.Cap.ROUND);
            for (int i = 1; i < 12; i++) {
                boolean major = i % 3 == 0;
                p.setColor(major ? ink : applyAlpha(ink, 0.45f)); p.setStrokeWidth((major ? 2f : 1.4f) * dp);
                double a = Math.toRadians(i * 30);
                float r0 = r - (major ? 5 : 3.5f) * dp;
                c.drawLine(cx + (float) Math.sin(a) * r0, cy - (float) Math.cos(a) * r0, cx + (float) Math.sin(a) * r, cy - (float) Math.cos(a) * r, p);
            }
            p.setStyle(Paint.Style.FILL); p.setColor(0xFFFF3B30);
            Path n = new Path(); n.moveTo(cx, cy - r - 1 * dp); n.lineTo(cx + 3.5f * dp, cy - r + 5 * dp); n.lineTo(cx - 3.5f * dp, cy - r + 5 * dp); n.close();
            c.drawPath(n, p);
            c.restore();
            String d = dirs[(int) Math.round((((b % 360) + 360) % 360) / 45.0) % 8];
            p.setColor(ink); p.setTextSize((d.length() > 1 ? 15 : 20) * dp);
            c.drawText(d, cx, cy - (p.descent() + p.ascent()) / 2, p);
            setContentDescription("Compass, heading " + Math.round((((b % 360) + 360) % 360)) + " degrees");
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
