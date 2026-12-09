package com.iosmaps.renderer.demo;

import android.app.Activity;
import android.os.Bundle;
import android.view.Gravity;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.Switch;
import android.widget.TextView;

/**
 * Purpose: app host for the reusable native map view with live native iOS tiles.
 * Invocation: launcher activity in the independent com.iosmaps.renderer.demo app.
 * Contract: TileStore owns network/decoding worker; destruction cancels it and
 * prevents late UI publication. Camera survives recreation. No bundled map area.
 * Visual: full-screen map, top area/status label, bottom palette, mode and zoom controls.
 * Verification: Java syntax parsing and real asset validation only; APK/UI unbuilt.
 */
public final class MapActivity extends Activity {
    private TileStore tiles;
    private NativeMapView map;
    private int modeBeforeNav = -1;           // map mode to put back when the route ends (navigation switches Map -> 3D)
    private IosNavView navView;   // "Real Nav" guides to a selected pin; "Sim Nav" opens the demo
    // Live trips (2026-12-05): long-press the map -> droppedPinCard -> "Directions" -> NavSession + NavService.
    private NavMapOverlay navOverlay;        // route line / car / pins over the map, follow camera
    private LinearLayout droppedPinCard, resumeBanner;
    private TextView droppedPinText, droppedPinTitle;
    private boolean pendingSteps;            // the trip about to start is an iOS 'Steps' trip (browse, no voice)
    private FrameLayout rootRef;
    private boolean insetsLogged;
    private LinearLayout recentsCard, recentsRows;   // iOS home 'Recents' (simrc-0056), shown after a place card closes   // title: 'Dropped Pin' or the place name after End Route
    private double[] pendingDest;            // destination waiting for the location permission answer
    private String pendingName;
    private LinearLayout controlsRef; private TextView statusRef;
    private static final int REQ_LOCATION = 41, REQ_NOTIFICATIONS = 42;

    // CI harness (Claude 2026-12-09, Build 2 Vulkan-vs-GLES emulator gate; debug builds only - Flutter-style debug trust
    // boundary for intent extras). "testTune" = "KEY=VALUE,KEY=VALUE": live-key overrides applied before the map and its
    // backend probe exist (the app replaces its rules with main's copy, which carries no Vulkan keys). Logged to DiagLog.
    private void applyTestTune(android.content.Intent intent) {
        String spec = intent == null ? null : intent.getStringExtra("testTune");
        if (spec == null || spec.isEmpty()) return;
        java.util.HashMap<String, Double> tune = new java.util.HashMap<>();
        for (String part : spec.split(",")) {
            int eq = part.indexOf('=');
            double value = Double.NaN;
            if (eq > 0) try { value = Double.parseDouble(part.substring(eq + 1).trim()); } catch (NumberFormatException ignored) { }
            if (Double.isFinite(value)) tune.put(part.substring(0, eq).trim(), value);
            else DiagLog.log("ci testTune rejected part=" + part);
        }
        com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.setTestTune(tune);
        DiagLog.log("ci testTune " + tune);
    }
    // "vkDiagnostic" = true: press the Debug "Vulkan clear test" once the backend probe accepted the device (retry 1 s, max 60).
    private void startVulkanDiagnostic(int attempt) {
        if (isFinishing() || isDestroyed()) return;
        if (map.testVulkanClear(false)) { DiagLog.log("ci vkDiagnostic started attempt=" + attempt); return; }
        if (attempt >= 60) { DiagLog.log("ci vkDiagnostic gave_up attempts=" + attempt); return; }
        map.postDelayed(() -> startVulkanDiagnostic(attempt + 1), 1000);
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        DiagLog.init(this);   // DEBUG perf trace upload (Claude 2026-12-01)
        if (BuildConfig.DEBUG) applyTestTune(getIntent());   // CI harness, before the map + backend probe exist
        // Test extra (emulator workflows): accept a GPU with no antialiased surface. Set before the GL surface exists.
        NativeGpuRenderer.allowNoMsaa = getIntent() != null && getIntent().getBooleanExtra("allowNoMsaa", false);
        // Purpose/Visual: full-screen map under transparent bars, with contrasting system icons.
        // Invocation: activity creation. Contract: native window APIs only; API guards preserve 26-29;
        // UI insets belong to the separate layer below. Verification: javac/source; device UI unexercised.
        boolean night = (getResources().getConfiguration().uiMode & android.content.res.Configuration.UI_MODE_NIGHT_MASK)
                == android.content.res.Configuration.UI_MODE_NIGHT_YES;
        getWindow().setStatusBarColor(android.graphics.Color.TRANSPARENT);
        getWindow().setNavigationBarColor(android.graphics.Color.TRANSPARENT);
        if (android.os.Build.VERSION.SDK_INT >= 29) getWindow().setNavigationBarContrastEnforced(false);
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            getWindow().setDecorFitsSystemWindows(false);
            int lightBars = android.view.WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                    | android.view.WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
            // getWindow().getInsetsController() dereferences the DecorView, which is null this early in onCreate (crash
            // ef7f223, PhoneWindow.getInsetsController NPE). getDecorView() creates it; its controller is a pending one
            // that applies once attached. Null-checked per View.getWindowInsetsController's @Nullable contract.
            android.view.WindowInsetsController ic = getWindow().getDecorView().getWindowInsetsController();
            if (ic != null) ic.setSystemBarsAppearance(night ? 0 : lightBars, lightBars);
            else DiagLog.log("edge-to-edge: no insets controller, bar icon colour left default");
        } else {
            int flags = android.view.View.SYSTEM_UI_FLAG_LAYOUT_STABLE | android.view.View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    | android.view.View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION;
            if (!night) flags |= android.view.View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | android.view.View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
            getWindow().getDecorView().setSystemUiVisibility(flags);
        }
        FrameLayout root = new FrameLayout(this);
        map = new NativeMapView(this);
        if (BuildConfig.DEBUG && getIntent().getBooleanExtra("vkDiagnostic", false)) startVulkanDiagnostic(0);   // CI harness
        // Reopen where the user left off (Claude 2026-12-01): saved-instance state first, else the last camera
        // stored on pause (Apple Maps / Google Maps reopen at the last place).
        if (state != null) map.restoreCamera(state);
        if (state != null && state.containsKey("nav.pendingLat")) {   // destination waiting for a permission answer (review B24)
            pendingDest = new double[]{state.getDouble("nav.pendingLat"), state.getDouble("nav.pendingLng")};
            pendingName = state.getString("nav.pendingName", "Dropped Pin");
        }
        else {
            android.content.SharedPreferences p = getSharedPreferences("camera", MODE_PRIVATE);
            if (p.contains("x")) {
                Bundle last = new Bundle();
                last.putDouble("map.centerX", Double.longBitsToDouble(p.getLong("x", 0)));
                last.putDouble("map.centerY", Double.longBitsToDouble(p.getLong("y", 0)));
                last.putFloat("map.zoom", p.getFloat("zoom", 1f));
                map.restoreCamera(last);
            }
        }
        root.addView(map, new FrameLayout.LayoutParams(-1, -1));
        FrameLayout ui = new FrameLayout(this);
        ui.setClipToPadding(false);   // map-coordinate overlay and nav tray may draw into system-bar areas
        root.addView(ui, new FrameLayout.LayoutParams(-1, -1));
        navOverlay = new NavMapOverlay(this, map);   // draws only; touches go through to the map
        ui.addView(navOverlay, new FrameLayout.LayoutParams(-1, -1));
        // Road names belong to NativeGpuRenderer's final GL pass, below these UI controls.
        // The map and its names share one frame; no independently presented Canvas sibling.
        TextView status = new TextView(this);
        map.setRenderErrorListener(status::setText);
        status.setText("Loading native map…");
        status.setTextColor(0xff17202a);
        status.setBackgroundColor(0xeefafafa);
        status.setPadding(20, 14, 20, 14);
        ui.addView(status, new FrameLayout.LayoutParams(-1, -2, Gravity.TOP));
        LinearLayout controls = new LinearLayout(this);
        controls.setOrientation(LinearLayout.VERTICAL);   // palette switch, mode buttons, then zoom/reset
        LinearLayout zoomRow = new LinearLayout(this), modeRow = new LinearLayout(this);
        // Purpose: keep every mode and zoom button inside the available screen width.
        // Invocation: bottom Map / 3D / Flyover and + / − / Reset rows on activity creation.
        // Contract: explicit horizontal rows and equal-width children; existing callbacks stay unchanged.
        // Visual: four equal-width mode buttons, including Satellite after Flyover, above zoom controls.
        // Verification: Java parsing and source sizing checks; phone layout awaits an authorized APK build.
        zoomRow.setOrientation(LinearLayout.HORIZONTAL); modeRow.setOrientation(LinearLayout.HORIZONTAL);
        zoomRow.setGravity(Gravity.CENTER_HORIZONTAL); modeRow.setGravity(Gravity.CENTER_HORIZONTAL);
        // Purpose: turn the new iOS appearance on/off while retaining the prior rendering branch.
        // Invocation: the bottom iOS appearance switch, above the loader, mode and zoom controls.
        // Contract: reuse the saved palette/appleColors preference; taps change colors/order/conditional road widths
        // through one immutable scene flag without refetching, repacking or replacing any engine.
        // Visual: centered system switch reads iOS appearance: ON or iOS appearance: OFF.
        // Verification: source/Java parsing; Android tap and persistence remain device-UNVERIFIED.
        android.content.SharedPreferences palettePrefs = getSharedPreferences("palette", MODE_PRIVATE);
        Switch paletteToggle = new Switch(this);
        paletteToggle.setChecked(palettePrefs.getBoolean("appleColors", true));
        showPalette(paletteToggle, paletteToggle.isChecked());
        map.setAppleColors(paletteToggle.isChecked());
        paletteToggle.setOnCheckedChangeListener((button, checked) -> {
            map.setAppleColors(checked);
            palettePrefs.edit().putBoolean("appleColors", checked).apply();
            showPalette(paletteToggle, checked);
        });
        LinearLayout.LayoutParams paletteLayout = new LinearLayout.LayoutParams(-2, -2);
        paletteLayout.gravity = Gravity.CENTER_HORIZONTAL;
        controls.addView(paletteToggle, paletteLayout);
        // Purpose: A/B test Current FIFO against the recovered iOS-style resource-queue subset.
        // Invocation: centered loader switch immediately below the palette switch.
        // Contract: persist user taps; TESTAPP_RESOURCE_LOADER is the first-use flag only;
        // camera/GPU/cache stay resident and running jobs finish in their captured mode.
        // Visual: system switch reads Current Flyover loader or iOS-style queue (experimental).
        // Verification: Java parsing/host queue tests; APK and real switch taps unbuilt.
        android.content.SharedPreferences loaderPrefs = getSharedPreferences("flyover-loader", MODE_PRIVATE);
        Switch loaderToggle = new Switch(this);
        loaderToggle.setChecked(loaderPrefs.getBoolean("resourceQueue",
                com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_RESOURCE_LOADER", 0d) == 1d));
        showLoader(loaderToggle, loaderToggle.isChecked());
        map.setResourceLoading(loaderToggle.isChecked());
        loaderToggle.setOnCheckedChangeListener((button, checked) -> {
            map.setResourceLoading(checked);
            loaderPrefs.edit().putBoolean("resourceQueue", checked).apply();
            showLoader(loaderToggle, checked);
            DiagLog.log("flyover loader switch=" + (checked ? "ios-style-queue" : "current"));
        });
        LinearLayout.LayoutParams loaderLayout = new LinearLayout.LayoutParams(-2, -2);
        loaderLayout.gravity = Gravity.CENTER_HORIZONTAL;
        controls.addView(loaderToggle, loaderLayout);
        // Purpose: compare the optional renderer with an explicit compatibility choice.
        // Invocation: forceGlesToggle, centered system switch below the Flyover loader.
        // Contract: exact TESTAPP_RENDER_BACKEND 0/1; controller saves user choice and
        // ignores later remote defaults. Updating its label/check does not emulate a tap.
        // Visual: Force OpenGL ES switch; off reads Auto (OpenGL ES during development).
        // Verification: host policy/parser checks; real Android taps deferred to CI.
        Switch forceGlesToggle = new Switch(this);
        map.setRenderBackendListener(value -> {
            forceGlesToggle.setOnCheckedChangeListener(null);
            forceGlesToggle.setChecked(value == 1);
            forceGlesToggle.setText(value == 1 ? "Force OpenGL ES" : "Auto (OpenGL ES during development)");
            forceGlesToggle.setOnCheckedChangeListener((button, checked) -> map.setRenderBackendMode(checked ? 1 : 0));
        });
        LinearLayout.LayoutParams backendLayout = new LinearLayout.LayoutParams(-2, -2);
        backendLayout.gravity = Gravity.CENTER_HORIZONTAL;
        controls.addView(forceGlesToggle, backendLayout);
        // Purpose: explicit clear/failure development gate, separate from normal Auto.
        // Invocation: debug-only rectangular buttons below Force OpenGL ES. Contract:
        // controller requires current hardware probe and Auto; validation is enabled.
        // Return button preserves camera, route and loaders. Visual: labeled test row.
        // Verification: Java parser/type delta; actual button/clear/fallback via later CI.
        if (BuildConfig.DEBUG) {
            LinearLayout diagnosticRow = new LinearLayout(this);
            String[] tests = {"Vulkan clear test", "Test Vulkan fallback", "Return to map"};
            for (int i = 0; i < tests.length; i++) {
                final int action = i;
                Button diagnosticButton = new Button(this); diagnosticButton.setText(tests[i]);
                diagnosticButton.setOnClickListener(view -> {
                    if (action == 2) map.endVulkanTest();
                    else if (!map.testVulkanClear(action == 1))
                        android.widget.Toast.makeText(this, "Select Auto and wait for a successful Vulkan compatibility check.",
                                android.widget.Toast.LENGTH_LONG).show();
                });
                diagnosticRow.addView(diagnosticButton, new LinearLayout.LayoutParams(0, -2, 1f));
            }
            controls.addView(diagnosticRow, new LinearLayout.LayoutParams(-1, -2));
            // Purpose: real opaque geometry milestone using current decoded map bytes.
            // Invocation: rectangular blue-path test buttons below clear/fallback controls.
            // Contract: metadata preconditions checked before handoff; no UI JNI allocation.
            // Visual: Vulkan fill test / Vulkan stroke test; map camera remains live.
            // Verification: actual host GPU payload/pixel checks; Android taps via later CI.
            LinearLayout geometryRow = new LinearLayout(this);
            for (int i = 0; i < 2; i++) {
                final boolean stroke = i == 1;
                Button geometryButton = new Button(this); geometryButton.setText(stroke ? "Vulkan stroke test" : "Vulkan fill test");
                geometryButton.setOnClickListener(view -> {
                    if (!map.testVulkanGeometry(stroke)) android.widget.Toast.makeText(this,
                            "Select Auto and wait for map data and the Vulkan check.",android.widget.Toast.LENGTH_LONG).show();
                });
                geometryRow.addView(geometryButton,new LinearLayout.LayoutParams(0,-2,1f));
            }
            controls.addView(geometryRow,new LinearLayout.LayoutParams(-1,-2));
        }
        controls.addView(modeRow, new LinearLayout.LayoutParams(-1, -2));
        controls.addView(zoomRow, new LinearLayout.LayoutParams(-1, -2));
        // Bottom row (Claude 5zer 2026-12-02): "+", "−", "Reset", then the three map mode buttons "Map", "3D", "Flyover"
        // (user: one for the regular map, one for 3D, one for Flyover). The active mode button is shown bold and fully
        // opaque, the other two dimmed; tapping one switches NativeMapView.setMode.
        // Purpose/Invocation: Satellite selects iOS mode 3 through the same styled mode-button callback.
        // Contract: active bold/opaque and inactive dim styling is shared. Verification: source-only, UI unbuilt.
        String[] names = {"+", "−", "Reset", "Map", "3D", "Flyover", "Satellite"};
        Button[] modeButtons = new Button[4];
        for (int i = 0; i < names.length; i++) {
            final int action = i;
            Button button = new Button(this);
            button.setText(names[i]);
            button.setContentDescription(i == 0 ? "Zoom in" : i == 1 ? "Zoom out" : i == 2 ? "Reset map"
                    : i == 3 ? "Regular map" : i == 4 ? "3D map" : i == 5 ? "iOS Flyover 3D" : "Satellite map");
            if (i >= 3) modeButtons[i - 3] = button;
            button.setOnClickListener(view -> {
                if (action >= 3) { map.setMode(action - 3); showMode(modeButtons, map.mode()); }
                else if (action == 2) map.resetCamera();
                else map.zoomAt(action == 0 ? 2f : 0.5f, map.getWidth() / 2f, map.getHeight() / 2f);
            });
            (i >= 3 ? modeRow : zoomRow).addView(button, new LinearLayout.LayoutParams(0, -2, 1f));
        }
        showMode(modeButtons, map.mode());
        ui.addView(controls, new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL));
        // Purpose: expose real guidance and simulated guidance as separate, explicit actions.
        // Invocation: tap Real Nav after dropping a pin, or tap Sim Nav for the existing demo.
        // Contract: Real Nav reuses requestTrip for permissions/GPS/service; Sim Nav reuses start without GPS.
        // Visual: distinct Real Nav and Sim Nav buttons share the bottom row's equal-width layout.
        // Verification: Java parse and source call-path review; Android compile and real taps remain UNVERIFIED.
        navView = new IosNavView(this);
        navView.setVisibility(android.view.View.GONE);
        navView.setGlassMap(map);   // frosted glass under the round nav buttons (GlassBlurPass)
        ui.addView(navView, new FrameLayout.LayoutParams(-1, -1));
        Button realNavButton = new Button(this);
        realNavButton.setText("Real Nav");
        realNavButton.setContentDescription("Real navigation to selected pin");
        realNavButton.setOnClickListener(view -> {
            if (pendingDest != null) {
                DiagLog.log("iosnav navigate selected pin");
                requestTrip(pendingDest, pendingName);
                return;
            }
            String hint = "Touch and hold the map to choose a destination, then tap Directions or Real Nav.";
            status.setText(hint);
            android.widget.Toast.makeText(this, hint, android.widget.Toast.LENGTH_LONG).show();
            DiagLog.log("iosnav choose destination");
        });
        Button simNavButton = new Button(this);
        simNavButton.setText("Sim Nav");
        simNavButton.setContentDescription("Simulated navigation demo");
        simNavButton.setOnClickListener(view -> {
            DiagLog.log("iosnav open demo");
            // the demo trip is a trip too: the one-time 'Getting There Safely' alert comes first (user phone 2026-12-05:
            // the alert never showed because only long-press -> Directions went through it)
            if (!getSharedPreferences("ios-nav-settings", MODE_PRIVATE).getBoolean("safetyAck", false)) {
                showSafetyAlert(view::performClick);
                return;
            }
            if (recentsCard.getVisibility() == android.view.View.VISIBLE) IosNavView.fade(recentsCard, false);
            if (droppedPinCard.getVisibility() == android.view.View.VISIBLE) IosNavView.fade(droppedPinCard, false);
            addRecent(IosNavView.DEST, IosNavView.DEST_LL[0], IosNavView.DEST_LL[1]);
            // map -> nav: browse controls leave and nav chrome enters together, 0.25 s ease-in-out (iOS GroupAnimation default)
            IosNavView.fade(controls, false);
            IosNavView.fade(status, false);
            enterNavMap();
            navView.start();
        });
        navView.setOnEnd(() -> {
            NavSession ended = NavSession.current();   // the destination, read before the trip ends
            navView.stop();   // a live trip ends here too (NavSession.end -> NavService stops)
            leaveNavMap();
            navOverlay.setDroppedPin(null);
            pendingDest = null; pendingName = null;   // ending a trip also clears its selected destination
            IosNavView.fade(droppedPinCard, false);
            IosNavView.fade(navView, false);
            IosNavView.fade(controls, true);
            IosNavView.fade(status, true);
            if (ended != null) showPlaceCard(ended.destLat, ended.destLng, ended.destName);
            else showPlaceCard(IosNavView.DEST_LL[0], IosNavView.DEST_LL[1], IosNavView.DEST);   // demo trip: its destination's card
        });
        controlsRef = controls; statusRef = status;
        buildTripCards(ui);   // rootRef and every later card/alert insertion now target the safe-area UI layer
        map.setLongPressListener((lat, lng) -> {
            if (navView.isLive() || navView.getVisibility() == android.view.View.VISIBLE) return;   // not while navigating
            showDroppedPin(lat, lng);
        });
        zoomRow.addView(realNavButton, new LinearLayout.LayoutParams(0, -2, 1f));
        zoomRow.addView(simNavButton, new LinearLayout.LayoutParams(0, -2, 1f));
        // Purpose: preserve browse/card safe-area positions while the native map fills the window.
        // Invocation: every system inset dispatch. Contract: root stays unpadded; all UI stays in original order.
        // Nav extends through bottom padding and owns button protection; route drawing cancels all padding
        // because NavMapOverlay consumes map-local pixels. Glass continues to subtract window coordinates.
        // Visual: map under both bars, controls safe, lower nav tray. Verification: javac/source only.
        ui.setOnApplyWindowInsetsListener((view, insets) -> {
            int left = insets.getSystemWindowInsetLeft(), top = insets.getSystemWindowInsetTop();
            int right = insets.getSystemWindowInsetRight(), bottom = insets.getSystemWindowInsetBottom();
            view.setPadding(left, top, right, bottom);
            FrameLayout.LayoutParams navLp = (FrameLayout.LayoutParams) navView.getLayoutParams();
            if (navLp.bottomMargin != -bottom) { navLp.bottomMargin = -bottom; navView.setLayoutParams(navLp); }
            int buttons = android.os.Build.VERSION.SDK_INT >= 30
                    ? insets.getInsets(android.view.WindowInsets.Type.tappableElement()).bottom
                    : android.os.Build.VERSION.SDK_INT >= 29 ? insets.getTappableElementInsets().bottom : bottom;
            navView.setNavigationInsets(bottom, buttons > 0 ? bottom : 0);
            FrameLayout.LayoutParams routeLp = (FrameLayout.LayoutParams) navOverlay.getLayoutParams();
            if (routeLp.leftMargin != -left || routeLp.topMargin != -top || routeLp.rightMargin != -right || routeLp.bottomMargin != -bottom) {
                routeLp.setMargins(-left, -top, -right, -bottom); navOverlay.setLayoutParams(routeLp);
            }
            if (!insetsLogged) { insetsLogged = true; DiagLog.log("edge-to-edge insets top=" + top + " bottom=" + bottom); }
            return insets;
        });
        setContentView(root);
        root.requestApplyInsets();
        tiles = new TileStore(getAssets(), new java.io.File(getFilesDir(), "native-tiles"), message -> {   // filesDir: permanent, the OS never clears it
            if (message != null || map.renderFailure() != null)   // null = offscreen/fallback tile arrived: redraw only
                status.setText(map.renderFailure() == null ? message : map.renderFailure());
            map.refreshVisible();
        });
        map.setTileStore(tiles);
        // A live trip still running (activity recreated: rotation, back from the notification) -> show it again.
        NavSession running = NavSession.current();
        if (running != null && !running.isEnded()) attachLive(running);
        else if (pendingDest != null) showDroppedPin(pendingDest[0], pendingDest[1]);
        else {
            Object[] saved = NavSession.savedTrip(this);   // the app process ended during a trip -> offer to resume
            if (saved != null) showResume((Double) saved[0], (Double) saved[1], (String) saved[2]);
        }
    }

    /**
     * Purpose: show the selected live destination consistently after a map long press or activity recreation.
     * Invocation: map long-press listener and onCreate when saved selection exists without a running trip.
     * Contract: selection, overlay pin and Directions card change together; route fetching waits for a user action.
     * Visual: red map pin and bottom white Dropped Pin card, coordinates, blue Directions capsule and grey close X.
     * Verification: Java parse/source call-path checks only; phone selection and rotation remain UNVERIFIED.
     */
    private void showDroppedPin(double lat, double lng) {
        DiagLog.log("iosnav dropped pin");
        if (recentsCard.getVisibility() == android.view.View.VISIBLE) IosNavView.fade(recentsCard, false);
        navOverlay.setDroppedPin(new double[]{lat, lng});
        pendingDest = new double[]{lat, lng}; pendingName = "Dropped Pin";
        droppedPinTitle.setText("Dropped Pin");
        droppedPinText.setText(String.format(java.util.Locale.US, "%.5f, %.5f", lat, lng));
        if (resumeBanner.getVisibility() == android.view.View.VISIBLE) IosNavView.fade(resumeBanner, false);
        IosNavView.fade(droppedPinCard, true);
    }

    // Purpose: keep the selected destination visible and removable before starting live guidance.
    // Invocation: onCreate builds the cards; Directions reuses requestTrip, and the close X discards the selection.
    // Contract: closing clears pendingDest/pendingName as well as the pin so Nav cannot start a dismissed trip.
    // Verification: Java parse/source review; phone card taps remain UNVERIFIED.
    // Visual: droppedPinCard — white rounded card at the bottom: "Dropped Pin" (bold), the coordinates in grey, a blue capsule
    // "Directions" and a round grey "✕". resumeBanner — same card style at the top: "Resume Route to <name>" (iOS
    // "[Navigation Top Banner View] Resume Route to %@") + "✕"; tap = start that trip again.
    private void buildTripCards(FrameLayout root) {
        float d = getResources().getDisplayMetrics().density;
        droppedPinCard = card(d);
        LinearLayout text = new LinearLayout(this); text.setOrientation(LinearLayout.VERTICAL);
        TextView title = new TextView(this); title.setText("Dropped Pin"); title.setTextSize(20); title.setTypeface(null, android.graphics.Typeface.BOLD); title.setTextColor(0xFF000000);
        droppedPinText = new TextView(this); droppedPinText.setTextSize(15); droppedPinText.setTextColor(0x993C3C43);
        droppedPinTitle = title;
        text.addView(title); text.addView(droppedPinText);
        droppedPinCard.addView(text, new LinearLayout.LayoutParams(0, -2, 1f));
        TextView go = new TextView(this); go.setText("Directions"); go.setTextSize(17); go.setTypeface(null, android.graphics.Typeface.BOLD);
        go.setTextColor(0xFFFFFFFF); go.setGravity(Gravity.CENTER); go.setPadding((int) (18 * d), (int) (10 * d), (int) (18 * d), (int) (10 * d));
        android.graphics.drawable.GradientDrawable gb = new android.graphics.drawable.GradientDrawable(); gb.setColor(0xFF007AFF); gb.setCornerRadius(22 * d); go.setBackground(gb);
        go.setOnClickListener(v -> { DiagLog.log("iosnav directions tapped"); pendingSteps = false; requestTrip(pendingDest, pendingName); });
        droppedPinCard.addView(go);
        // stepsButton — blue capsule 'Steps' beside Directions. iOS shows 'Steps' on route cards when guidance is not offered
        // (rc1 simrc-0010 'StepsLabel'); it opens the same Steps view: the route maneuver by maneuver, no voice.
        TextView stepsBtn = new TextView(this); stepsBtn.setText("Steps"); stepsBtn.setTextSize(17); stepsBtn.setTypeface(null, android.graphics.Typeface.BOLD);
        stepsBtn.setTextColor(0xFFFFFFFF); stepsBtn.setGravity(Gravity.CENTER); stepsBtn.setPadding((int) (16 * d), (int) (10 * d), (int) (16 * d), (int) (10 * d));
        android.graphics.drawable.GradientDrawable sb = new android.graphics.drawable.GradientDrawable(); sb.setColor(0xFF007AFF); sb.setCornerRadius(22 * d); stepsBtn.setBackground(sb);
        stepsBtn.setOnClickListener(v -> { DiagLog.log("iosnav steps tapped"); pendingSteps = true; requestTrip(pendingDest, pendingName); });
        LinearLayout.LayoutParams stLp = new LinearLayout.LayoutParams(-2, -2); stLp.leftMargin = (int) (8 * d);
        droppedPinCard.addView(stepsBtn, stLp);
        droppedPinCard.addView(closeX(d, () -> {
            IosNavView.fade(droppedPinCard, false);
            navOverlay.setDroppedPin(null);
            pendingDest = null; pendingName = null;   // closing discards the selection so Real Nav cannot start it
            showRecents();
        }));
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM);
        lp.setMargins((int) (12 * d), 0, (int) (12 * d), (int) (170 * d));
        root.addView(droppedPinCard, root.indexOfChild(navView), lp);
        resumeBanner = card(d);
        TextView rt = new TextView(this); rt.setTextSize(17); rt.setTextColor(0xFF007AFF); rt.setTypeface(null, android.graphics.Typeface.BOLD);
        resumeBanner.addView(rt, new LinearLayout.LayoutParams(0, -2, 1f));
        resumeBanner.addView(closeX(d, () -> { IosNavView.fade(resumeBanner, false); NavSession.clearSavedTrip(this); }));
        FrameLayout.LayoutParams rl = new FrameLayout.LayoutParams(-1, -2, Gravity.TOP);
        rl.setMargins((int) (12 * d), (int) (60 * d), (int) (12 * d), 0);
        root.addView(resumeBanner, root.indexOfChild(navView), rl);
        rootRef = root;
        // recentsCard — iOS home sheet 'Recents' section (simrc-0056): bold 'Recents ›' header, rows with a dark round
        // turn-arrow icon, the place name, grey 'From My Location' and a '•••' menu. Shown when a place card is closed.
        // STAND-IN: the iOS home sheet (search field, Places, Your Guides) is not built in this test app; only Recents.
        recentsCard = new LinearLayout(this);
        recentsCard.setOrientation(LinearLayout.VERTICAL);
        android.graphics.drawable.GradientDrawable rg = new android.graphics.drawable.GradientDrawable(); rg.setColor(0xF2FFFFFF); rg.setCornerRadius(28 * d);
        recentsCard.setBackground(rg); recentsCard.setElevation(8 * d); recentsCard.setPadding((int) (16 * d), (int) (14 * d), (int) (12 * d), (int) (10 * d));
        recentsCard.setVisibility(android.view.View.GONE); recentsCard.setClickable(true);
        LinearLayout rHead = new LinearLayout(this); rHead.setGravity(Gravity.CENTER_VERTICAL);
        TextView rTitle = new TextView(this); rTitle.setText("Recents ›"); rTitle.setTextSize(22); rTitle.setTypeface(null, android.graphics.Typeface.BOLD); rTitle.setTextColor(0xFF000000);
        rHead.addView(rTitle, new LinearLayout.LayoutParams(0, -2, 1f));
        rHead.addView(closeX(d, () -> IosNavView.fade(recentsCard, false)));
        recentsCard.addView(rHead);
        recentsRows = new LinearLayout(this); recentsRows.setOrientation(LinearLayout.VERTICAL);
        recentsCard.addView(recentsRows);
        FrameLayout.LayoutParams rcl = new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM);
        rcl.setMargins((int) (12 * d), 0, (int) (12 * d), (int) (170 * d));
        root.addView(recentsCard, root.indexOfChild(navView), rcl);
    }

    // ---- Recents (prefs "recents": one 'lat\tlng\tname' line per trip, newest first, max 10) ----
    private java.util.List<String[]> recents() {
        java.util.List<String[]> out = new java.util.ArrayList<>();
        String all = getSharedPreferences("recents", MODE_PRIVATE).getString("list", "");
        for (String line : all.split("\n")) { String[] f = line.split("\t", 3); if (f.length == 3) out.add(f); }
        return out;
    }

    private void saveRecents(java.util.List<String[]> list) {
        StringBuilder b = new StringBuilder();
        for (int i = 0; i < list.size() && i < 10; i++) b.append(list.get(i)[0]).append('\t').append(list.get(i)[1]).append('\t').append(list.get(i)[2]).append('\n');
        getSharedPreferences("recents", MODE_PRIVATE).edit().putString("list", b.toString()).apply();
    }

    private void addRecent(String name, double lat, double lng) {
        java.util.List<String[]> list = recents();
        for (java.util.Iterator<String[]> it = list.iterator(); it.hasNext(); ) if (it.next()[2].equals(name)) it.remove();
        list.add(0, new String[]{String.valueOf(lat), String.valueOf(lng), name});
        saveRecents(list);
        DiagLog.log("iosnav recents add " + name + " n=" + Math.min(10, list.size()));
    }

    /** Fill and show the Recents card (nothing when there are no trips yet). */
    private void showRecents() {
        java.util.List<String[]> list = recents();
        if (list.isEmpty()) return;
        float d = getResources().getDisplayMetrics().density;
        recentsRows.removeAllViews();
        for (int i = 0; i < list.size() && i < 3; i++) {
            final String[] r = list.get(i);
            LinearLayout row = new LinearLayout(this); row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(0, (int) (10 * d), 0, (int) (10 * d));
            TextView icon = new TextView(this); icon.setText("↱"); icon.setTextSize(20); icon.setTextColor(0xFFFFFFFF); icon.setGravity(Gravity.CENTER);
            android.graphics.drawable.GradientDrawable ig = new android.graphics.drawable.GradientDrawable(); ig.setColor(0xFF3A3A3C); ig.setCornerRadius(22 * d); icon.setBackground(ig);
            row.addView(icon, new LinearLayout.LayoutParams((int) (44 * d), (int) (44 * d)));
            LinearLayout tx = new LinearLayout(this); tx.setOrientation(LinearLayout.VERTICAL);
            TextView n = new TextView(this); n.setText(r[2]); n.setTextSize(19); n.setTypeface(null, android.graphics.Typeface.BOLD); n.setTextColor(0xFF000000);
            TextView f = new TextView(this); f.setText("From My Location"); f.setTextSize(16); f.setTextColor(0x993C3C43);
            tx.addView(n); tx.addView(f);
            LinearLayout.LayoutParams txl = new LinearLayout.LayoutParams(0, -2, 1f); txl.leftMargin = (int) (12 * d);
            row.addView(tx, txl);
            TextView more = new TextView(this); more.setText("•••"); more.setTextSize(18); more.setTextColor(0xFF3C3C43);
            more.setPadding((int) (12 * d), (int) (8 * d), (int) (8 * d), (int) (8 * d)); more.setContentDescription("More");
            more.setOnClickListener(v -> {
                android.widget.PopupMenu m = new android.widget.PopupMenu(this, v);
                m.getMenu().add("Remove");
                m.setOnMenuItemClickListener(it -> {
                    java.util.List<String[]> cur = recents();
                    for (java.util.Iterator<String[]> x = cur.iterator(); x.hasNext(); ) if (x.next()[2].equals(r[2])) x.remove();
                    saveRecents(cur);
                    DiagLog.log("iosnav recents remove " + r[2]);
                    if (cur.isEmpty()) IosNavView.fade(recentsCard, false); else showRecents();
                    return true;
                });
                m.show();
            });
            row.addView(more);
            row.setOnClickListener(v -> {
                IosNavView.fade(recentsCard, false);
                showPlaceCard(Double.parseDouble(r[0]), Double.parseDouble(r[1]), r[2]);
            });
            recentsRows.addView(row);
        }
        if (recentsCard.getVisibility() != android.view.View.VISIBLE) IosNavView.fade(recentsCard, true);
        DiagLog.log("iosnav recents shown n=" + Math.min(3, list.size()));
    }

    /**
     * 'Getting There Safely' (iOS alert before the first trip, simrc-0009): glass card, bold title, grey body
     * "Be safe and pay attention to your surroundings. Always observe posted signs and local laws." and a grey 'OK'
     * capsule. Shown once (prefs ios-nav-settings 'safetyAck'); OK continues to the trip that was asked for.
     */
    private void showSafetyAlert(Runnable then) {
        float d = getResources().getDisplayMetrics().density;
        FrameLayout layer = new FrameLayout(this);
        layer.setBackgroundColor(0x33000000); layer.setClickable(true); layer.setElevation(30 * d);
        LinearLayout card = new LinearLayout(this); card.setOrientation(LinearLayout.VERTICAL);
        android.graphics.drawable.GradientDrawable cg = new android.graphics.drawable.GradientDrawable(); cg.setColor(0xF2F7F7F7); cg.setCornerRadius(34 * d);
        card.setBackground(cg); card.setPadding((int) (30 * d), (int) (22 * d), (int) (16 * d), (int) (16 * d));
        TextView t = new TextView(this); t.setText("Getting There Safely"); t.setTextSize(20); t.setTypeface(null, android.graphics.Typeface.BOLD); t.setTextColor(0xFF000000);
        TextView b = new TextView(this); b.setText("Be safe and pay attention to your surroundings. Always observe posted signs and local laws.");
        b.setTextSize(17); b.setTextColor(0x993C3C43); b.setPadding(0, (int) (6 * d), (int) (14 * d), (int) (20 * d));
        TextView ok = new TextView(this); ok.setText("OK"); ok.setTextSize(17); ok.setTextColor(0xFF000000); ok.setGravity(Gravity.CENTER);
        android.graphics.drawable.GradientDrawable og = new android.graphics.drawable.GradientDrawable(); og.setColor(0x1F787880); og.setCornerRadius(24 * d); ok.setBackground(og);
        card.addView(t); card.addView(b);
        card.addView(ok, new LinearLayout.LayoutParams(-1, (int) (48 * d)));
        FrameLayout.LayoutParams cl = new FrameLayout.LayoutParams((int) (320 * d), -2, Gravity.CENTER);
        layer.addView(card, cl);
        ok.setOnClickListener(v -> {
            getSharedPreferences("ios-nav-settings", MODE_PRIVATE).edit().putBoolean("safetyAck", true).apply();
            rootRef.removeView(layer);
            DiagLog.log("iosnav safety alert OK");
            then.run();
        });
        layer.setAlpha(0f);
        rootRef.addView(layer, new FrameLayout.LayoutParams(-1, -1));
        layer.animate().alpha(1f).setDuration(250).start();
        DiagLog.log("iosnav safety alert shown");
    }

    /**
     * iOS End Route -> the destination's place card (VERIFIED simrc-0042..0072, journal 15:54Z). Same card as the dropped
     * pin, titled with the place name, pin on the map; "Directions" starts a new trip there. STAND-IN: iOS's full place
     * card (photos, hours, actions) is not built — this app has no place data.
     */
    private void showPlaceCard(double lat, double lng, String name) {
        pendingDest = new double[]{lat, lng}; pendingName = name;
        navOverlay.setDroppedPin(pendingDest);
        droppedPinTitle.setText(name);
        droppedPinText.setText(String.format(java.util.Locale.US, "%.5f, %.5f", lat, lng));
        IosNavView.fade(droppedPinCard, true);
        DiagLog.log("iosnav end -> place card " + name);
    }

    private LinearLayout card(float d) {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.HORIZONTAL); c.setGravity(Gravity.CENTER_VERTICAL);
        android.graphics.drawable.GradientDrawable g = new android.graphics.drawable.GradientDrawable(); g.setColor(0xFFFFFFFF); g.setCornerRadius(20 * d);
        c.setBackground(g); c.setElevation(8 * d); c.setPadding((int) (16 * d), (int) (12 * d), (int) (12 * d), (int) (12 * d));
        c.setVisibility(android.view.View.GONE); c.setClickable(true);
        return c;
    }

    private TextView closeX(float d, Runnable onTap) {
        TextView x = new TextView(this); x.setText("✕"); x.setTextSize(14); x.setTextColor(0xFF8E8E93); x.setGravity(Gravity.CENTER);
        android.graphics.drawable.GradientDrawable g = new android.graphics.drawable.GradientDrawable(); g.setColor(0xFFE5E5EA); g.setCornerRadius(15 * d); x.setBackground(g);
        x.setContentDescription("Close");
        x.setOnClickListener(v -> onTap.run());
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams((int) (30 * d), (int) (30 * d)); lp.leftMargin = (int) (10 * d);
        x.setLayoutParams(lp);
        return x;
    }

    private void showResume(double lat, double lng, String name) {
        TextView t = (TextView) resumeBanner.getChildAt(0);
        t.setText("Resume Route to " + name);
        t.setOnClickListener(v -> { IosNavView.fade(resumeBanner, false); pendingSteps = false; requestTrip(new double[]{lat, lng}, name); });
        IosNavView.fade(resumeBanner, true);
        DiagLog.log("iosnav resume banner shown");
    }

    // Location permission first (precise for turn-by-turn; Android 13+ also asks to post the navigation notification).
    private void requestTrip(double[] dest, String name) {
        if (dest == null) return;
        if (!getSharedPreferences("ios-nav-settings", MODE_PRIVATE).getBoolean("safetyAck", false)) {   // once, before the first trip
            showSafetyAlert(() -> requestTrip(dest, name));
            return;
        }
        pendingDest = dest; pendingName = name;
        boolean fine = checkSelfPermission(android.Manifest.permission.ACCESS_FINE_LOCATION) == android.content.pm.PackageManager.PERMISSION_GRANTED;
        boolean coarse = checkSelfPermission(android.Manifest.permission.ACCESS_COARSE_LOCATION) == android.content.pm.PackageManager.PERMISSION_GRANTED;
        if (fine || coarse) {
            // Android 13+: the navigation notification needs its own permission; ask even when location was already
            // allowed, without holding the trip back (review B23)
            if (android.os.Build.VERSION.SDK_INT >= 33 && checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS)
                    != android.content.pm.PackageManager.PERMISSION_GRANTED) {
                DiagLog.log("iosnav asking notification permission");
                requestPermissions(new String[]{android.Manifest.permission.POST_NOTIFICATIONS}, REQ_NOTIFICATIONS);
            }
            beginTrip();
            return;
        }
        java.util.List<String> ask = new java.util.ArrayList<>(java.util.Arrays.asList(
                android.Manifest.permission.ACCESS_FINE_LOCATION, android.Manifest.permission.ACCESS_COARSE_LOCATION));
        if (android.os.Build.VERSION.SDK_INT >= 33) ask.add(android.Manifest.permission.POST_NOTIFICATIONS);
        DiagLog.log("iosnav asking location permission");
        requestPermissions(ask.toArray(new String[0]), REQ_LOCATION);
    }

    @Override public void onRequestPermissionsResult(int code, String[] perms, int[] results) {
        super.onRequestPermissionsResult(code, perms, results);
        if (code == REQ_NOTIFICATIONS) {
            boolean ok = results.length > 0 && results[0] == android.content.pm.PackageManager.PERMISSION_GRANTED;
            DiagLog.log("iosnav notification permission granted=" + ok + (ok ? "" : " (no turn card in the notification shade / lock screen)"));
            return;
        }
        if (code != REQ_LOCATION) return;
        boolean any = false;
        for (int i = 0; i < perms.length; i++)
            if (results[i] == android.content.pm.PackageManager.PERMISSION_GRANTED
                    && (perms[i].equals(android.Manifest.permission.ACCESS_FINE_LOCATION) || perms[i].equals(android.Manifest.permission.ACCESS_COARSE_LOCATION))) any = true;
        DiagLog.log("iosnav location permission granted=" + any);
        if (any) beginTrip();
        else statusRef.setText("Turn on Location Services to allow this app to determine your location.");   // iOS LocationServiceAlert_Title wording
    }

    private void beginTrip() {
        if (pendingDest == null) return;
        IosNavView.fade(droppedPinCard, false);
        if (resumeBanner.getVisibility() == android.view.View.VISIBLE) IosNavView.fade(resumeBanner, false);
        if (recentsCard.getVisibility() == android.view.View.VISIBLE) IosNavView.fade(recentsCard, false);
        addRecent(pendingName, pendingDest[0], pendingDest[1]);
        NavSession s = NavSession.start(this, pendingDest[0], pendingDest[1], pendingName, pendingSteps);
        attachLive(s);
    }

    private void attachLive(NavSession s) {
        IosNavView.fade(controlsRef, false);
        IosNavView.fade(statusRef, false);
        navOverlay.setDroppedPin(null);
        if (!s.stepsOnly) enterNavMap();   // Steps mode stays on the flat map (rc1 simrc-0037)
        navView.startLive(s, navOverlay);
    }

    /**
     * Purpose: restore the remembered navigation Map choices on GO, demo and live reattachment.
     * Invocation: enterNavMap before the navigation overlay starts. Contract: IosNavView.navMapMode is the
     * sole preference-to-mode mapping; retain the pre-trip mode for unchanged leaveNavMap restoration.
     * Visual: Standard flat/3D or Satellite; the overlay applies the saved tilt. Verification: javac/source only.
     */
    private void enterNavMap() {
        if (modeBeforeNav >= 0) return;
        modeBeforeNav = map.mode();
        map.setMode(IosNavView.navMapMode(getSharedPreferences("ios-nav-settings", MODE_PRIVATE), modeBeforeNav));
        DiagLog.log("iosnav map mode " + NativeMapView.MODE_NAMES[modeBeforeNav] + " -> " + NativeMapView.MODE_NAMES[map.mode()]);
    }

    private void leaveNavMap() {
        if (modeBeforeNav < 0) return;
        if (map.mode() != modeBeforeNav) map.setMode(modeBeforeNav);
        else map.restoreModePitch();   // same mode (e.g. Satellite + nav 3D): nav's tilt must not stay after the route
        DiagLog.log("iosnav map mode back to " + NativeMapView.MODE_NAMES[modeBeforeNav]);
        modeBeforeNav = -1;
    }

    // Purpose: name the active appearance branch for sighted users and accessibility services.
    // Invocation: palette preference restore and every bottom-switch tap.
    // Contract: label mirrors the persisted choice; NativeMapView owns immutable scene publication.
    // Visual: bottom switch reads iOS appearance: ON/OFF; OFF restores the existing base styling.
    // Verification: source/Java parsing; device presentation remains UNVERIFIED.
    private static void showPalette(Switch toggle, boolean apple) {
        toggle.setText(apple ? "iOS appearance: ON" : "iOS appearance: OFF");
        toggle.setContentDescription(apple ? "iOS appearance on; switch off to restore previous styling"
                : "iOS appearance off; switch on to apply iOS styling");
    }

    // Purpose/Visual: centered bottom switch names the selected loading policy.
    // Invocation: restore or tap. Contract: label/accessibility mirror state; no full iOS parity claim.
    // Verification: Java parse; actual screen/tap path unbuilt.
    private static void showLoader(Switch toggle, boolean resource) {
        toggle.setText(resource ? "iOS-style queue (experimental)" : "Current Flyover loader");
        toggle.setContentDescription(resource ? "iOS-style resource queue; switch to current loader"
                : "Current Flyover loader; switch to experimental iOS-style resource queue");
    }

    // Mode buttons look: the active one bold + opaque, the others normal + 55% opaque.
    private static void showMode(Button[] buttons, int mode) {
        for (int i = 0; i < buttons.length; i++) {
            boolean on = i == mode;
            buttons[i].setTypeface(null, on ? android.graphics.Typeface.BOLD : android.graphics.Typeface.NORMAL);
            buttons[i].setAlpha(on ? 1f : 0.55f);
        }
    }

    // Purpose: bind on-demand GL work to the existing activity lifecycle.
    // Invocation: Android pause/resume; rendering resources rebuild on a new context.
    // Contract: preserve camera/TileStore; GLSurfaceView owns its thread/context waits.
    // Visual: returning to the map redraws current resident coverage and controls.
    // Verification: AOSP contract/source checks; Android lifecycle execution pending.
    @Override protected void onPause() {
        Bundle now = new Bundle();
        map.saveCamera(now);
        getSharedPreferences("camera", MODE_PRIVATE).edit()
                .putLong("x", Double.doubleToLongBits(now.getDouble("map.centerX")))
                .putLong("y", Double.doubleToLongBits(now.getDouble("map.centerY")))
                .putFloat("zoom", now.getFloat("map.zoom")).apply();
        map.onPause();
        super.onPause();
    }
    @Override protected void onResume() {
        super.onResume();
        map.onResume();
        map.refreshVisible();
    }

    @Override protected void onSaveInstanceState(Bundle state) {
        map.saveCamera(state);
        if (pendingDest != null) {
            state.putDouble("nav.pendingLat", pendingDest[0]); state.putDouble("nav.pendingLng", pendingDest[1]);
            state.putString("nav.pendingName", pendingName);
        }
        super.onSaveInstanceState(state);
    }
    // Back closes the nav "Voice & Settings" sheet first when it is open (older back path; on Android 13+ IosNavView
    // also registers an OnBackInvokedCallback while the sheet is open). Otherwise normal back.
    @SuppressWarnings("deprecation")
    @Override public void onBackPressed() {
        if (navView != null && navView.closeSettingsForBack()) return;
        super.onBackPressed();
    }
    // Purpose (Claude 2026-12-07, OOM fix): Android memory signal (UI hidden / background / low) -> drop decoded tiles and
    // GPU tiles not on screen. The app never handled this before; the phone crashed at the 512 MB heap three times.
    // References: Google Maps SDK memory best practices (forward onTrimMemory to the map view), MapLibre onLowMemory.
    @Override public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        if (level < TRIM_MEMORY_UI_HIDDEN && level != TRIM_MEMORY_RUNNING_LOW && level != TRIM_MEMORY_RUNNING_CRITICAL) return;
        if (tiles != null) tiles.trimMemory(level);
        if (map != null) map.trimMemory(level);
    }
    @Override protected void onDestroy() {
        if (tiles != null) tiles.close();
        if (navView != null) navView.release();   // drop the demo clock and shut down text-to-speech
        super.onDestroy();
    }
}
