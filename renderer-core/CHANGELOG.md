# Changelog

## 2026-12-07 3D ground shows its real colours (green cemeteries and parks)
- 2026-12-08: Smoother map: a new Screen 60/90/120 Hz button (the map was stuck at 60 Hz), less work on every camera move, the zoom fade no longer re-draws the old view when nothing moved, and street-name depth checks no longer make the phone wait for the graphics chip. The map looks the same.
- 2026-12-08: Test build with a full stutter check: every step of drawing a frame is now timed, plus how long the graphics chip takes, how long the phone waits between frames, main-thread camera work, memory clean-ups, phone heat, processor speed and the busiest background jobs. The map looks the same.
- Fewer hitches when new street names appear: starting a new page for name images no longer clears 4 MB in one frame, only the thin border around each name.
- Test builds now record, for each slow frame, which part of drawing street and place names took the time, so the next label speed-up can target the right step.
- See-through filled shapes made of triangles are drawn the careful way again, so overlapping pieces can never show an extra tinted patch; see-through lines keep the faster one-pass drawing.
- 3D, zoomed in: park and cemetery edges along sidewalks were jagged or wavy instead of straight. Up close the app was stretching the zoomed-out ground colour map (about 1-2 m squares), so a straight edge became a big staircase. iOS does not use that map up close and draws the real shapes instead. Now, from zoom 16 in (where iOS stops using that map), parks, cemeteries and other land areas are drawn from their real outlines on top of the 3D ground (the same colours as Map mode), so edges stay straight; roads and paths still draw on top. (The first try only switched over for tiles borrowing a zoomed-out map; the phone showed the tiles up close use their own zoom-14 map, so it never switched.) Not yet checked on the phone.
- 3D: the ground colour edges were jagged (square steps) when zoomed in, because the ground colour map is magnified past the zoom iOS uses it at. Each point now looks at the 4 nearest map pixels and draws the border between two colours as a smooth line with a soft edge, instead of squares. Checked on the computer (8x magnified render: steps became straight edges); not yet checked on the phone.
- Map mode: zoomed in, parks and cemeteries still turned grey-beige. The detailed map pieces carry a whole-tile ground layer that turns #e7e1dc from zoom 16, and it was drawn on top of the park and cemetery greens. It is now drawn first, under them (same order as 3D). Checked on the computer with the real cemetery tile; not yet checked on the phone.
- 3D: the cemetery went beige again inside after paths were moved on top of the ground, because beige land-use areas from the flat map now also drew on top. Where the 3D ground colours are shown, those flat land fills are skipped again (the ground already has those colours); roads, paths and water still draw on top. Not yet checked on the phone.
- 3D: paths and small roads inside parks and cemeteries were hidden under the new ground colours. The 3D ground is now drawn first and the map's paths, roads and water on top of it, like iOS. Flat ground also now shows exactly its own colour (the earlier dimming made the cemetery green darker than the parks next to it); slopes and kerbs keep their shading. Not yet checked on the phone.
- Map mode: parks and cemeteries in Apple's detailed-map areas (for example Cemetery of the Evergreens) turned beige once you zoomed in, because iOS hides their green fill there and relies on the 3D ground instead. Map mode now keeps them green at every zoom. This is on purpose different from iPhone; 3D is unchanged. Not yet checked on the phone.
- In 3D, zoomed-in ground (like the cemetery) turned white. The 3D lighting made flat ground about 1.5 times too bright, so its colours went to pure white. Ground now uses the same brightness measured on the iPhone that 3D buildings already use, so the cemetery stays green and roads and sidewalks are no longer washed out. Not yet checked on the phone.
- Zooming out no longer shows big cream patches. While you were zoomed in, the app threw away the zoomed-out map pieces to save memory, so zooming back out showed nothing until they reloaded (about half a second to a second). Now the zoomed-out pieces covering what is on screen are kept (at most 8, about 48 MB, and dropped when memory is really tight), so there is always something to show. Not yet checked on the phone.
- The temporary test logging for the 3D ground colours (including a once-a-second screen colour read) is removed again.
- In 3D, some parks and cemeteries (for example Cemetery of the Evergreens, Queens) were plain white while Map mode showed them green. In these detailed-map areas, iOS hides the flat park fill and colours the 3D ground pixel by pixel from Apple's ground map that ships in each tile. The test app now does the same thing, so these areas show grass green, paving and so on. This also covers every other place that uses the same ground map.
- The ground map is unpacked in native code when the tile is drawn, so it adds no memory pressure in Java. While the ground colours are still loading, the ground keeps its old flat colour. Checked on the computer with real tiles; not yet checked on the phone.
- Zooming in no longer turns those areas beige. Apple only sends the ground map with zoom 14 and 15 tiles; closer tiles get one plain beige ground colour, so on a real iPhone the cemetery also goes from green to beige as you zoom in. On request, the test app now keeps the colours from the nearest zoomed-out tile that has a ground map, lined up exactly with it (computer check: zoom-16 ground matched its zoom-15 parent on 97.8% of pixels). This one is on purpose different from iPhone. Not yet checked on the phone.
## 2026-12-07
- The paler other-route line now reaches all the way to your route where it branches off, instead of starting a short gap away.
- The paler other-route lines no longer show along the stretch they share with your route, so you only see one line there.
- Opening the bottom trip panel no longer moves the map and pushes the car up under the turn sign; the car stays put.
- When the car marker goes behind a building it now shows through faintly in a paler blue, like on iPhone.
- In dark mode the route lines (main, other routes, and the faint parts behind buildings) now use the iPhone's dark-mode blues.
- The faint part of the other routes behind buildings now uses the iPhone's own colours for it.
- The paler other-route lines now also hide behind buildings and show only faintly through them, instead of being drawn on top.
- Flyover (Satellite with 3D) now shows satellite photos as the ground wherever the 3D city has not loaded or does not exist, instead of the standard map.
- The faint see-through part of the route (behind buildings) no longer shows dark stacked circles at turns and corners.
- Fixed the blue route line turning pale on open streets when zoomed in close. Only a building or tree standing in front of the route now fades it; raised kerbs, sidewalks and bridges no longer do.
- Fixed the app running out of memory and closing after a while on the map. The flat map no longer keeps the 3D building and 3D street data in memory or on the graphics chip; that data now loads only when you switch to 3D, and is let go again when you leave 3D.
- Map tiles show up sooner in the flat map, because each tile no longer waits for 3D data it doesn't draw, and tiles you just panned away from stay ready instead of reloading.
- The app now frees map memory when Android asks it to (for example when you switch to another app).
- 3D mode uses much less memory: once a tile's 3D buildings and streets are on the graphics chip, the app lets go of its own copy of them, and loads them back from the phone's saved copy only if they are needed again.
- Tapping 3D now shows the buildings first and only then tilts the camera, so the city is already standing when the view leans over instead of buildings popping up mid-tilt. If loading takes longer than 1.5 seconds the tilt starts anyway.
- 3D no longer lags when you zoom out over a big area: the far part of the tilted view now uses simpler map tiles, like on iPhone, so far fewer tiles and buildings are drawn at once.
- Buildings no longer flash dark brown for a moment when they first appear in 3D; they now wait until their real colours have loaded.
- Map tiles load faster in the flat map: it no longer builds the 3D street surfaces or downloads the extra 3D tree tiles it never shows; 3D still gets them when you switch to it.
- While the flat map sits still, the app quietly prepares the 3D version of the tiles on screen and saves it, so switching to 3D is quick again.
- In 3D, once you are zoomed in to street level (zoom 15 and closer), buildings now reach all the way to the horizon instead of stopping halfway up the screen.
- The map no longer fills in tile by tile: while new detail is loading, the whole screen shows one coarser level, then switches to the detailed view all at once.
- The tiles just past the edge of the screen now load right away instead of waiting for the map to stop, so panning rarely shows the blurrier stand-in.
- When zoomed out, the map no longer builds street-level 3D detail you can't see from that height: the zoomed-out map pieces skip the kerb and sidewalk shapes and no longer download extra tree tiles. On the phone these took about 0.15 seconds and up to half a second of waiting per piece. Up close nothing changes. Not yet checked on the phone.
- Zooming out fast to an area you had not visited no longer shows blank space at the edges. Besides the zoomed-out pieces under the screen, the app now also loads one ring of zoomed-out pieces around it (only at the coarsest prefetch level, after everything else), so a quick zoom-out lands on a rough map that then sharpens all at once. Not yet checked on the phone.
- Tilted 3D: map pieces toward the horizon are now drawn with as much detail as their real distance needs, not as if they were right under you. Far pieces draw sidewalks, kerbs and crosswalks flat instead of as raised 3D shapes, use simpler trees, and skip trees too small to see (under about 1.5 pixels). The same map pieces are used as before; only how detailed they are drawn changes. Not yet checked on the phone.
- 3D: the far part of the view no longer holds up the whole picture. Near the horizon, map pieces show their flat map first and their buildings rise up into place (about 1 second) when ready, the way iPhone grows buildings into newly shown areas; buildings in front of you are never hidden while the horizon loads. Very tall buildings (like the Empire State Building) now show up from further out than zoom 15, and far buildings too small to see (under about 2 pixels) are not drawn at all. Not yet checked on the phone.
- Far-away streets, water and land areas now use simpler outlines. Each map piece keeps two trimmed copies of its outlines (for when it looks 4x and 16x smaller), and a piece toward the horizon or zoomed far out draws the copy that still looks the same within about 1 pixel. Shapes smaller than a pixel (tiny islands, median pieces) are left out of those copies. The logs now show how many triangles were drawn compared to the full count. Saved map pieces are rebuilt once after this update. Not yet checked on the phone.
- Smoother drawing and less battery waste, using what we learned on the Google-map app: the phone is now told how long each map frame takes, so it speeds the processor up only while frames are running late and lets it slow down when they are not (Android performance hint). The app also ships a list of its own code to pre-compile, so a freshly installed copy stops pausing to compile code while you move the map (this takes effect after the phone next charges while idle). Tree downloads and tree-model building now run at low priority so they no longer compete with drawing. Not yet checked on the phone.
- 3D: buildings no longer vanish for a moment while you zoom or pan. When the map briefly shows the coarser map pieces (which have no 3D buildings) while sharper pieces load, the buildings you were already looking at now stay on screen until the sharper pieces with their own buildings are ready (at most 3 seconds). Not yet checked on the phone.
- 3D: below zoom 15 the app again shows no 3D buildings. The "tall buildings show from further out" change drew every building on any map piece that had one tall tower, which left a hard edge across the screen with all buildings on one side. It stays switched off until it can pick out only the tall buildings themselves.
- Fewer big hitches: see-through map shapes (lines and areas drawn partly transparent) are now drawn in one step instead of three, which was the biggest cost in the slowest frames (one frame spent a third of a second on them while zoomed out). The picture is the same: a test on the box drew the same shapes both ways and got identical pixels. Not yet checked on the phone.
- Smoother pinch-zoom and a faster start: the map now re-sorts what to draw only when you cross a whole zoom level, instead of on every tiny zoom step, and the hidden graphics speed test that ran each time the map opened is switched off. The app also now logs every slow frame with how its time was split, so the next round of fixes can target exactly what causes each hitch. Not yet checked on the phone.
- Tilted map: no more hard line where the streets turn from grey to white. Close-up map pieces carry a grey road surface that iPhone draws over the streets from zoom 13 to 14 on, but the coarser pieces used toward the horizon do not have it, so near streets looked grey and far streets white with a line between. Now the grey road surface is drawn only when every part of the view has it; otherwise the streets are white everywhere. Not yet checked on the phone.
- Map mode: building shapes are now all on screen or none at all. When the map is tilted, the far part uses coarser map pieces that have no building shapes, so the shapes used to stop along a hard line; now, whenever any part of the view lacks them, none are drawn, and they all come back together once every part of the view has them.
- When zooming out reveals new ground, the old picture now fades into the new one over 0.3 seconds instead of snapping, the same soft hand-over other map apps use (Leaflet, OpenLayers, MapLibre). The app also now records any frame where no map was drawn at all, to track down the one-frame "only street names" flash. Not yet checked on the phone.
- Zooming out now also switches all at once: the old view stays on screen whole until the new, zoomed-out view is ready as one level, instead of new tiles appearing one by one around the edges. Not yet checked on the phone.
- In 3D, buildings now appear only once you are zoomed in to zoom 15 or closer (and then reach the horizon, as before). Further out, 3D shows the ground and trees without buildings. Not yet checked on the phone.
- While the flat map sits still, the app now also prepares the extra tiles the tilted 3D view will show (not only the ones on screen), so tapping 3D has them ready. Not yet checked on the phone.
- Zooming in no longer goes almost blank for a second. The slightly zoomed-out map pieces (2 levels out) are now loaded right away and kept even when the phone asks the app to free memory, the way iPhone and MapLibre keep what the current view relies on. Not yet checked on the phone.

## 2026-12-06
- The car marker now lies flat on the map and tilts with the 3D view, like the iPhone badge, instead of always facing the screen.
- The navigation camera now behaves like iPhone: tilted steeply with the car low on screen on a straight road, flattening to a top-down view as you reach a turn, and the overview fits the route between the sign and the bottom card.
- Where a building stands in front of the route in 3D, the blue line now hides behind it and shows only as a faint thin line through the building, like on iPhone (when zoomed in to street level).
- The car marker during navigation now looks like the iPhone one: a blue disc with a white rim and a rounded white arrow, with a soft shadow, and a little bigger than before.
- In the navigation Map card, choosing Satellite with 3D Map on now shows the 3D Flyover view, like on iPhone. Satellite with 3D off stays flat satellite, and tapping Standard leaves Flyover.
- Opening or closing the bottom trip panel with a tap now moves the road-name pill and the recenter button smoothly along with it, instead of leaving them in place and then jumping when the panel stops.
- The blue route line now uses the iPhone's own navigation blue and dark-blue outline, and gets wider as you zoom in, the same way it does on iPhone. Other suggested routes use the iPhone's paler blue.
- When the "Then" turn hint under the big sign goes away, the sign now shrinks smoothly and the compass and round buttons slide up with it, instead of leaving a frosted gap and then jumping up.
- The blue route line, the car, traffic lights and the destination pin are now drawn together with the map itself, so they stay stuck to the road while you pan, zoom or turn the map instead of lagging behind it.
- Routes now come straight from Apple to the phone instead of through our server, so starting navigation is faster and no longer slows down when the server is busy.
- During navigation the other suggested routes show as paler blue lines; tap one to switch to it.
- Map logs and the navigation voice keep working when the phone's network can't look up the server's name: the app then connects straight to the server's address.
- If the route download drops or the server hiccups, the app quietly tries again (up to 2 more times) instead of showing an error.
- The navigation voice no longer switches voices so often: when the next line is not downloaded yet, it fetches that line first and waits up to 4 seconds before using the phone's voice.

## 2026-12-05 Navigation screens now match iOS Maps
- The speaker button opens a Voice Controls card like on iPhone: pick Muted, Alerts Only or Unmuted, and the voice volume (Louder, Normal, Softer). It closes by itself after a few seconds. "More Settings" at the bottom still opens the full settings.
- Only two round buttons on the right, as on iPhone. The route button switches to overview, and its icon changes so you can tap it again to go back to following the car.
- Pull the bottom card up: your destination, Add Stop, Voice Controls and End Route, laid out like iOS.
- While rerouting, the sign is a compact "Rerouting…" with a spinner (no lanes or second row), and the arrival, minutes and miles turn into blank grey bars until the new route is ready, like iOS.
- Pulling the sign down now opens the step list almost to the bottom of the screen; tap the arrow at the bottom or swipe up to close it.
- When you arrive, the sign and buttons go away and the bottom card shows how far the destination is, with End Route.
- After you move the map, a round Recenter button appears at the bottom left.
- Starting navigation now switches a flat map to 3D with buildings and glides the camera into the tilted driving view (instead of jumping); ending the route puts your map mode back.
- While the step list is open, the bottom card, road name, speed sign and round buttons hide underneath it; closing the list slides it back up, and only then do they come back.
- The Add Stop list can now be closed: tap outside it, use Back, or tap the X.
- The first sign now reads "Start on <road>" with a start symbol and no distance, like iOS.
- When you move the map, a compass appears at the top left; it turns with the map, and tapping it turns the map north up.
- The next street you turn onto is shown on a white label at the turn on the map.
- When you arrive the map flattens to a top-down view, and if the destination is off the road a walking line with a walker badge leads to it.
- Ending the route shows the destination's card on the map, with Directions to go there again.
- The round map buttons (route, speaker, Recenter, compass) are now see-through glass with a soft shadow, like iOS.
- The map behind those round buttons is now blurred (frosted glass), like iOS.
- The map is now also blurred behind the top direction sign (and the open step list) and the bottom arrival card.
- Before your first trip, a "Getting There Safely" reminder appears once, like on iPhone (also before the Nav demo trip). Ending the demo trip now shows its destination card too.
- New "Steps" button on a place card: browse the route one turn at a time on a black sign with page dots. Swipe to move between turns and the map follows. The bottom card shows "To <place>" and the trip time, with Details and End Route. No voice in this mode.
- Details shows the whole route: your location, every turn with its exact distance, the destination, plus Report an Issue and Share.
- Closing a place card now shows your Recents: the places you navigated to, with a ••• menu to remove one.
- The step list now opens and closes as one smooth rounded panel: the bottom corners stay round the whole way, the "Then" row joins the list without a seam, and the list always starts at its first step.
- The sign now shows iOS's own wording for where you are, with the road's shield drawn in the text, e.g. "Stay on [280] North" or "Merge onto [101] North". Long distances count down in whole miles ("36 mi").
- Traffic lights on your route now show as small traffic-light icons on the map near you.
- When you park before reaching the place, the arrival card says "Parking" and how far it is to walk, e.g. "100 ft to Pier 39".
- The map dims a little behind the pulled-up bottom card and behind the Voice Controls card; the sign stays bright.
- New Map button under the speaker button during navigation: switch between Standard and Satellite and turn the 3D map off or on. Your choice is remembered for the next trip.
- The top sign and the bottom card now use the same see-through glass as the round buttons.
- New 'iOS Glass' switch in the Map card flips between that glass and a stronger iOS-style look (darker sign, lighter card, slightly whiter buttons, more colourful map behind the glass). Your choice is remembered.
- Fixed: the app closed right away on opening after the full-screen map change.
- Fixed: starting navigation tilts the map smoothly into 3D again, and the Map card's 3D switch tilts smoothly instead of jumping.
- Fixed: navigation keeps the map style you were browsing in (Flyover, 3D or Satellite) until you pick a different one in the Map card.
- Fixed: the map no longer stays tilted after you end a route.
- Fixed: the bottom card is solid dark again at night.
- New: the real GPS navigation work is now in this build too. "Real Nav" guides you to a pin you dropped, and "Sim Nav" plays the demo trip, both with the new iOS-style screens.
- Fixed: Real Nav no longer sits on "Locating". It now uses the phone's combined location (GPS, Wi-Fi and cell together), so your position arrives quickly even before satellites are found.
- Fixed: the route line is blue again. Its colour was being read wrong, so it showed up as a faint white line that blended into the roads.
- The map now fills the whole screen, under the status bar and the bottom bar, like iOS.
- The bottom card now sits lower, closer to the bottom edge like iOS (just above the buttons if your phone shows navigation buttons).
- Lane arrows in the demo trip now only appear as you get close to the turn, like iOS, instead of the whole time.
- Fixed: grey boxes left on the bottom card after a reroute, the 'Then' row not coming back after a reroute, lane arrows staying under 'Rerouting…', and the map staying dim after opening the step list.
## 2026-12-05 Satellite mode (iOS mode 3): Apple style-7 imagery as a fourth mode button
- User: "We need sat mode". iOS VectorKit 24B156 via REA (claude-review/sat-mode/SPEC_DRAFT.md): createMode case 3 = SatelliteMapEngineMode; its raster layer 9 = RasterRenderLayer type 2 ("Textured" pipeline, no CLUT, no reverse alpha, no time fade); RasterTileResourceDecoder stores 2 bytes/pixel as (rgb555<<1)|1; a 4-byte reply is an empty tile whose parent is kept in a 150-entry LRU; GridLogic satellite background (0.3176,0.3176,0.3176,1) read from the dyld cache.
- New SatelliteTiles.java (fetch/cache/decode workers + GL quad pass), "Satellite" button after Flyover, MODE_SATELLITE=3 (pitch 0 on entry), style-7 tilesets (scale 1 and 2, zooms 1-22, manifest version) parsed by NativeTileClient, CDN accessKey signing shared from AppleFlyoverSource (unchanged body). Vector tiles, labels, trees and Flyover are not drawn in this mode.
- Loading: tiles in view plus ancestors up to TESTAPP_SAT_ANCESTORS (3) levels up, coarse first; TESTAPP_SAT_FETCHERS (4) parallel fetchers; missing tiles draw the nearest loaded ancestor cropped. Budgets: TESTAPP_SAT_GPU_MB 96, TESTAPP_SAT_DISK_MB 150, TESTAPP_SAT_UPLOAD_MS 4, TESTAPP_SAT_SCALE 1 (flyover-rules.json). RGB5_A1 upload falls back to RGBA8 (logged).
- Logs (DiagLog "sat"): per tile ok/empty/FAILED with http, bytes, fetch/decode/upload ms; summary every 2 s. Live probe 2026-12-04: style=7&size=2&scale=1&v=10491 -> HTTP 200 JPEG 512x512. Implemented by Codex (Astra) from the REA brief, reviewed + parallel fetch/ancestor limit by Claude. Not phone-checked.

## 2026-12-04 street names: lay out only the road under the word (name drawing time)
- Phone log (a9555e3): the GL-thread label pass spent 35-343 ms per second re-laying staged names (glEntriesMs, ~5,000 placements/s) and up to 132 ms/s on fading names (glExitsMs). Every placement projected EVERY vertex of the name's whole road and measured every segment with Math.hypot.
- LabelProjector.place: projects outward from the anchor segment only until the road covers half the word's width on each side (plus one vertex), stopping at a hidden vertex or the road end exactly as before. RoadLabelPath uses sqrt instead of Math.hypot (screen pixels cannot overflow). Applies to the GL pass, fading names and the background stager.
- Host check (WindowTest, 193,385 random roads with hidden-vertex gaps, both reading directions): windowed result identical to whole-road result in every case (0 mismatches); sqrt vs hypot moves letters <= 0.0005 px; vertices projected 29.3M -> 1.48M on those synthetic roads.
- roadLabelDiag adds glOcclusionMs (depth-test time inside entries), projVerts and places (road vertices projected per placed name). Android javac error count unchanged. Not phone-checked.

## 2026-12-04 tiles and their outlines switch together even when part of the view is new
- User: building outlines "don't load all at once ... one tile's outline and then the next, you can see it swipe across the screen". Phone log (a9555e3): holdNoCover 7-20 per second, holdTimeouts 0 - the whole-view hold (iOS PendingSceneLogic) was dropped for the entire screen whenever any single incoming tile reached past the old view (pan edge, zoom), so every tile then appeared on its own as its outlines finished.
- NativeGpuRenderer.holdOrSwitch: with partial cover the hold continues. The old complete view keeps drawing on top; incoming tiles outside it (ready or not) are drawn under it through the existing per-tile no-flash path; when every incoming tile is ready the whole view switches at once. TESTAPP_SCENE_HOLD_MS (1500 ms) still bounds the hold; holdNoCover now counts partial-cover holds. Host: Android javac error count unchanged. Not phone-checked.

## 2026-12-04 fewer tile requests: prefetch waits for visible tiles and a still camera
- Phone log 05:48 (aed7bbe, working network): 471 tile requests in 19 s, up to 70 per second, for 41 visible tiles. Each z14 tile costs 7 requests (base, roads, street surface, 4 building children); 73 prefetch/border tiles were downloaded and 69 started tiles were abandoned (SKIP) as the camera moved.
- TileStore.pump: non-visible keys (z-2/z-4 zoom-out prefetch and the border ring) start only when every visible key is loaded and the wanted list has not changed for TESTAPP_PREFETCH_IDLE_MS (live FlyoverRules key, default 400 ms; 0 restores the old behaviour). A visible completion re-pumps; motion ending is a timed re-pump. Visible tiles are unchanged (same order, same 6 workers).
- cacheDiag adds prefetchHeld (pump passes that held prefetch in the last second). Not iOS-derived: iOS has GeoServicesConfig MaxConcurrentTileRequests (key 0x400000d6) and GEOTileLoaderConfiguration backpressureControlCountLimit, default values not yet read (needs a GeoServices REA session). Host: Android javac error count unchanged. Not phone-checked.

## 2026-12-04 tile requests back off app-wide when Apple refuses them (no more request storms)
- Phone log 06:18-06:20 UTC (build 4643113, network 24.46.87.198): 1,071 tile requests refused with HTTP 403 for only 248 tiles, up to 134 per second. The same key/version/auth replayed from the box at 06:22 got 200 VMP4 for the exact failing tiles; via a residential proxy 1 of 6 requests got the identical empty Fastly/Varnish 403 (Retry-After 0). Apple's edge refuses some requests with a valid key; the app kept hammering because each tile only backed off on its own and every 403 was re-requested immediately after a (cooldown) refresh.
- NativeTileClient: any 401/403/429/5xx now starts an app-wide pause of all tile requests (10 s, doubling with +-20% jitter, max 5 min, Retry-After respected). During the pause requests fail locally with ServerPause (no network); TileStore schedules each tile's retry after the pause. When it ends exactly one probe request goes out; its success resumes traffic, its refusal doubles the pause. Requests already in flight when a pause began do not lengthen it. A refusal is re-requested only if the manifest refresh really produced newer credentials (refreshIfStale returns boolean).
- Logs: tilePause start/probe/resumed with strikes and locally skipped count (auto-uploaded DiagLog). Host check: Android javac error count unchanged (only missing okhttp/protobuf). Not phone-checked.

## 2026-12-04 filled areas drawn as plain triangles (iOS ear clipping), no stencil pass
- Phone logs (builds e05c8b5/aed7bbe): with 12-20 tiles on screen, resident tiles took up to 25-47 ms per frame; stencil-filled draws were the largest part (stencilMaxMs 15-23 ms vs directMaxMs 5-8 ms). Every land-cover/park/water path did a scissored stencil clear + stencil pass + cover quad.
- iOS (VectorKit 24B156 symbols): md::PolygonLayerDataSource::buildMeshes -> -[VKPolygonGroup addPolygon:accessor:triangulator:withRounder:] -> geo::Triangulator::earclipPolygon (createLinkedList(...Orientation), linkListInHashSpace = z-order hashed ear clipping): polygons are triangulated on the CPU when the tile's meshes are built and drawn as triangles.
- New EarClip.java = port of mapbox earcut 2.2.4's outer-ring path (ISC). TilePath.prepare(false) ear-clips every fill ring on the tile worker; a path draws directly when opaque and all rings are exact (triangle area == ring area), else it keeps the old fan + stencil fill. 3-point rings (surface/crosswalk/roof meshes) are emitted unchanged (byte-identical, host test).
- Data check (8 real base tiles, 4,738 rings / 91,720 points): every ring counter-clockwise, nested rings same orientation (stacked shapes, no holes), no self-intersections; all 4,738 ear-clip exactly (deviation 0), 78 ms total on the box. So the union of triangles equals the old nonzero stencil fill. Translucent fills keep the stencil (no double blending).
- CACHE_FORMAT 12 (cached tiles are re-prepared with triangles). roadLabelDiag adds fillRings / fillFallbackPaths. Host tests: BuildingFootprintsHostTest PASS (byte-identical), FootprintDiskCacheHostTest PASS, fill/bowtie/stroke checks PASS. Phone not yet checked.

## 2026-12-04 rotated zoom: whole view switches at once again; faster cold start; label time split
- User videos 01:47:41 / 01:48:03 (build aed7bbe). Frames 4.4-4.6 s: the new detailed tile faded in semi-transparent over the old zoomed-out view with a slanted (rotated) edge, while the corner beyond it still showed only the old view = the pale "wedge". Log: holdFrames=0 the whole time.
- Cause (code): NativeGpuRenderer.covers() allowed the iOS-style whole-view hold only when the old view's tiles filled their full bounding rectangle. A rotated view's tile set is an L/staircase shape, never a rectangle, so the hold was refused on every rotated zoom and each tile faded in on its own. Now the exact union is tested (rectangle subtraction, host-checked on 7 cases: L shape, gaps, 4/3 children, clipped tiles, straddling). While holding, ready new tiles that reach past the old view are drawn under it, so a pan edge never shows bare background. gl log adds holdNoCover.
- Cold start after "Clear data": the first tile fetch waited for the 1.2 s style load before even asking for the manifest ("styles loaded ms=1227" and "refresh=start" in the same ms). NativeTileClient now fetches manifest + tile while styles load and waits for styles only right before decoding.
- roadLabelDiag v=2 adds glUploadMs/glUploads/glEntriesMs/glExitsMs (GL-thread label time split), to target the remaining label cost.
- Grey dots in the videos: Android "Show taps" developer option (follows fingers, 2 during pinches); not drawn by the app.
- Phone not yet checked.

## 2026-12-04 street/place names chosen off the GL thread (iOS label staging)
- User: "more dropped frames". Phone log on e05c8b5: with 10+ tiles on screen frames fall to ~41/s (avg 17.6 ms, max 32 ms), and the label pass alone took ~0.4 s of every second on the GL thread (labelPassDiag wallTotalUs up to 626k/s while pinching). Thermal 0, battery 37 C: not heat. Earlier builds show the same (not a regression of e05c8b5).
- iOS (VectorKit 24B156 symbols): md::LabelManager::layoutForStaging / StandardLabeler::layoutLabelsForStaging choose and collide labels in the background (tryWaitForBkgdUpdateComplete) every updateIntervalInMs (fallback 100 ms, `mov w0,#0x64` at 0x1b6677158); md::Label::layoutForDisplay re-lays only the staged labels each frame.
- Now the same split: new LabelStager (worker thread "label-stage") walks every drawn tile's names, applies the same zoom gates, house-number gate, curved-road layout/bend limits and collision grid, and publishes the admitted names in order + the raster wanted set. MapRoadLabels.draw (GL) re-projects only those names with the frame's camera, uploads words, runs the depth test, fades and draws. Names hidden by 3D geometry stay out of staging until the depth test sees them again. Projection/layout code moved unchanged into LabelProjector (one per thread). Live key TESTAPP_LABEL_STAGE_MS (default 100, 0 = as soon as idle). roadLabelDiag v=2 adds stages, stageMsMax, staged, hidden.
- Behaviour change (as on iOS): which names win a collision can lag the camera by up to one staging interval; positions still follow the camera every frame. Host javac against android.jar: no errors in the changed files. Phone not yet checked.

## 2026-12-04 last building tile that would not decode ("bldg attribute index")
- Apple building tile z15 9652/12303 (Manhattan/Brooklyn area) threw "bldg attribute index", so its buildings were missing.
- Cause, proven with iOS's own decoder: GeoServices gcl::gpcc Impl::decode run under the emulator (emu_gpcc_hdr.py) on this tile reads 3 attributes and leaves the origin 0. The header's bounding-box flag was 0, which means the origin AND the 4 box fields are absent; our parser always read them, slid 4 fields out of place and found 0 attributes.
- bldg142.cpp parse_sps now reads the origin + box fields only when the flag is set. Box check: 203 of 203 real sample tiles decode (the tile now gives a 4 KB mesh). Phone not yet checked.

## 2026-12-04 tile flash = fade layer ignored map rotation
- User screen recording (737 frames, build 69bcd55): frames 165, 168, 175 (3.4-3.7 s) show cream wedges/blocks over the map for single frames; the map was turned 19-36 deg (log rotate events) and fadeUnderMiss stayed 0, so the previous fade-under fix was not this.
- Cause (code): the tile fade layer was cleared to opaque land and blended back over a screen rectangle computed WITHOUT bearing/pitch, so the cleared land around a rotated fading tile washed over neighbouring tiles. Now the layer starts transparent, each fading tile paints its own ground through its rotated outline, and the blend uses only painted pixels inside the tile's projected bounds. Phone not yet checked.

## 2026-12-04 whole-view switch (iOS pending scene)
- User asked for iOS's way: "switches to the new view all at once". iOS (VectorKit md::PendingSceneLogic, decompiled) prepares the new view's tiles off-screen and keeps showing the old view until they are ready.
- Each frame now first prepares every tile of the incoming view (GPU upload within the frame budget, buildings ready) without drawing it. While any is not ready, the last COMPLETE view keeps being drawn with the new camera; when all are ready the whole view switches at once and the tile fade runs from what was on screen. Held only while the complete view fully covers the area still loading (else its edge would be blank), and at most TESTAPP_SCENE_HOLD_MS (live key, default 1500 ms, 0 = off); then the per-tile hold takes over.
- render() split into prepare() + drawPrepared() (same drawing). gl log adds holdFrames/holdSwitches/holdTimeouts. Phone not yet checked.

## 2026-12-04 missing buildings in Brooklyn: one bad building piece no longer drops a whole tile
- User: "no buildings in Brooklyn" (screenshots: none at z18; some areas with, some without at z13).
- Each z14 map tile takes its buildings from four z15 Apple building tiles (style 73). One child that failed to download or decode threw away all four children's buildings, and the building-less tile was then kept in the decoded disk cache for good (it is never re-fetched).
- Box check on 204 current Apple z15 building tiles around Bed-Stuy/Crown Heights/Manhattan: Bed-Stuy 14/4826/6161 and Crown Heights 14/4827/6162 decode fine today (355k/328k vertices), so the phone's gaps come from saved building-less tiles. Two real decoder gaps found: (1) chapter 142 stored uncompressed (flag byte 0, e.g. z15 9659/12311) failed "bldg chapter inflate" - now read as stored; (2) z15 9652/12303 still fails "bldg attribute index" (needs Apple's own decoder to resolve; separate task).
- Now: each child decodes on its own (a failure only loses its quarter); a tile with any failed building child is not written to the decoded disk cache, so it is retried next time; CACHE_FORMAT 11 clears saved tiles so building-less copies are rebuilt from the raw tiles once. Phone not yet checked.

## 2026-12-04 tile flash: fades start from what was on screen
- User: "a tile flash sometimes". Code read: a new tile faded in over the previous frame's SCENE list, which also names tiles that were never drawn (still uploading, or waiting for their buildings; phone log bd46dc7 had up to 220 held tile-draws/s). If those could not draw, that area showed only background during the fade. Fades now start from the tiles actually drawn last frame (plus fades already showing); a held tile that becomes ready now fades in over what was there instead of popping.
- New gl log field fadeUnderMiss counts fade frames whose underlying tile could not draw. Live key TESTAPP_FADE_FROM_DRAWN (1 default, 0 = old behaviour) for comparison. Cause not yet proven on the phone.

## 2026-12-04 buildings come back from disk, styles start loading at launch
- Phone log (a4a23b1): all tiles came from the decoded disk cache (~0.1 s each), but each still rebuilt its building fill/outline (up to 228 ms per tile on 2 threads) while the tile waited for it (held up to 45/s). Built footprints are now saved per tile (file keyed by the building data: length + CRC32 + Adler32) and read back on the next load; 256 MB budget, oldest trimmed. Host check FootprintDiskCacheHostTest: byte-identical reread, damaged file rebuilt.
- Startup: the first six visible tiles from disk all finished together at 1.1-1.25 s (later ones ~0.1 s); the tile workers wait on the shared map-style load. That load now starts when the tile client is created and logs its time ("styles loaded ms="), so the next log shows whether it is the cause.
- roadLabelDiag adds footprintDiskHits/Misses/MsMax. Phone not yet checked.

## 2026-12-04 house numbers from zoom 18
- User: numbers should only appear from the zoom in their screenshot (E 61st-62nd St; street spacing 80 m on ~206 pt = zoom ~18.2). Numbers now start at zoom 18 instead of iOS's 16 (live key TESTAPP_NUMBER_MIN_ZOOM). Log of a4a23b1 also showed frames 6.5-7.5 ms, 44 rasters/s, 1 tile reload; phone look not yet checked.

## 2026-12-04 smoother zoom-in: numbers stop thrashing, tile cache stops reloading
- Phone log (build 50b577d, 03:54 UTC): at z16+ up to 3093 house numbers were on screen; only placed words reserved space, so every overlapping number also requested a word image. The 32-slot raster queue then recycled finished images before they were drawn (~5000 rasters/s, 2-16 used), label pass ~0.9 s of every second, frames 30-36 ms. A word still being prepared now keeps its space (roads too), and number sizes are measured once per look instead of every frame.
- Tile cache was 64 MB (256 MB heap / 4) for 33-47 wanted z14 tiles of 1-4.4 MB: it evicted wanted and visible tiles and reloaded 1154 tiles in 38 s. largeHeap (512 MB class on this phone) doubles it to 128 MB, and prefetch now only loads tiles that fit after all higher-priority wanted tiles; visible tiles always load.
- Heat: the per-second view line now logs thermal status, 10 s headroom and battery temperature (none was logged before). Phone not yet checked.

## 2026-12-03 house numbers and zoomed-in street names use the small street-name look
- User: zoomed-in street names were "too grey" vs the small ones, and house numbers should look exactly like the small street names.
- iOS style data gives some streets light #bdceea text with a near-black halo at sizes 19-30 when zoomed in; any such light-on-dark street style now uses the small street look (font medium-g4 width 100 -> Android sans-serif-medium, #333333 text, #f8f8f6cc halo, 10.5). House numbers use exactly that look. The SF number fonts and number style tables are removed.
- Tiles wait for their buildings again by default (TESTAPP_FOOTPRINT_WAIT_MS 0); no tile is drawn without them. Phone not yet checked.

## 2026-12-03 no blank tiles while buildings are built
- Phone log (build 496ff26): building outlines took 145-290 ms per tile with up to 20 tiles/s needing them on 2 threads, so the queue kept growing and tiles waiting for their buildings stayed blank (held up to 155 tiles/s); GPU evictions (20-30/s) also forced rebuilds.
- Outlines are 3x lighter: one segment quad per wall edge, without the round cap disks (sub-pixel at ~1 px width). Build queue now does the newest request first. A tile waits at most 300 ms for its buildings (live key TESTAPP_FOOTPRINT_WAIT_MS), then is drawn and the buildings join when ready.
- Host check BuildingFootprintsHostTest: fill byte-identical, outline equals the old stroke's segment quads. Phone not yet checked.

## 2026-12-03 house numbers use iOS's narrow SF, not squeezed letters
- User: the house numbers looked like an OpenStreetMap font (the street/place words are fine).
- iOS reads "width=60" from the number style as SF's width axis ('wdth' = 60) — VectorKit esl::FontKey::initialize (+0x14) -> grl::FontManager::fontForKey. The app instead drew a full-width SF cut squeezed to 60% (setTextScaleX 0.6).
- Both number fonts are re-cut from iOS 24B156 SFUI.ttf at wdth 60, opsz 17 (Medium G4: wght 510, GRAD 464.02; Semibold: wght 590, GRAD 400) and drawn without squeezing. Phone look not yet checked.

## 2026-12-03 buildings appear together with their tile
- User: "the buildings layer is also async" (outlines appeared after their tile since the lazy-outline change).
- In Map mode with the iOS look, a tile is now drawn only once its building fill/outline is on the GPU; until then the previous view stays (held tiles + tile fade), so the tile and its buildings fade in together. Outlines are still built off the tile-load path (2 threads, now normal priority) and not kept in the Java heap.
- Phone not yet checked.

## 2026-12-03 street-name pass: skip names that cannot reach the screen
- Phone log 2026-12-03 22:55-23:05: label pass ~10 ms per frame (median), worst 23-99 ms, with house numbers off; 15-27k road names per second were fully projected and then rejected (offPath). Frames over 33 ms in 46 of 102 one-second windows.
- A road name whose anchor is farther off screen than its own length + text height is now skipped before its road line is projected (exactly the same names are shown). Road raster keys are cached per label instead of rebuilt every frame.
- roadLabelDiag adds culledOffscreen. Phone not yet checked.

## 2026-12-03 tiles fade in again
- The tile cross-fade (parked 2026-12-01 behind a code flag) is on by default: a newly loaded tile fades in over its predecessor in 300 ms (ease-out). Live key TESTAPP_TILE_FADE_MS (default 300, 0 = off) changes or disables it without a rebuild.
- Earlier measurement (build 10): 10-20 ms per fading frame, worst 107.6 ms; the user liked it and felt no lag then. Phone not yet checked with this build.

## 2026-12-03 tiles no longer reload slowly because of building outlines
- Phone log 2026-12-03 22:43 (build e724a84): the 64 MB tile memory cache evicted and reloaded visible tiles 660 times in 27 s; each reload took ~87 ms (was ~13 ms) because building outlines were rebuilt inside every tile load (up to 270 ms per tile), and tiles grew from ~2.2 MB to ~4.0 MB, so fewer fit. Tiles kept popping in.
- Outlines are now built only for tiles drawn in Map mode with the iOS look ON, on 2 background-priority threads, after the tile is already shown; the GPU copy is kept and the Java copy freed right after upload. They are no longer part of tile size, tile loading or the disk cache. Outlines can appear a moment after their tile.
- Phone smoothness not yet checked.

## 2026-12-03 house numbers on main + lag/out-of-memory fixes for numbers and building outlines
- Merged codex/building-address-appearance-20261203 (fc6a8cb: OSM house numbers drawn as iOS building numbers, flat building fill/outline, iOS appearance switch). Decoded-tile cache format -> 10 (both sides had used 9); old caches re-decode once.
- Phone log 2026-12-03 22:29 (outlines build): frames 20-31 ms avg / up to 116 ms, label pass up to 104 ms, heap 145->218 MB, then OutOfMemoryError x3 in BuildingFootprints.fromMesh (via saved-tile load) and NativeGpuRenderer.path.
- Outlines: BuildingFootprints now writes the packed GPU arrays directly (no per-triangle/per-edge float arrays, no 5-float temp vertices, no boxed HashSet<Long>). Output is byte-identical to before (renderer-core/BuildingFootprintsHostTest.java, 40 meshes incl. >65k-vertex ones).
- Draw loop: path id map is now a primitive LongLongMap (was Map<Long,Long>, one Long allocated per drawn path per frame).
- House numbers: only numbers on screen (plus 96 px) are considered each frame, after the z16 / Map mode / iOS-appearance gate; label keys are cached per label instead of rebuilt every frame.
- Building/number style now also loads for saved tiles (decoded-cache path and place-enrichment path), not only after a network fetch.
- roadLabelDiag adds numbersMax, numbersOnScreenMax, footprintTiles, footprintMsMax, footprintKB, heapMB. Phone smoothness not yet checked.

## 2026-12-03 type 75 (iOS Flyover) behind the iOS-style loader switch (branch claude/type75-ios-loader-v2)
- Only when the bottom switch reads "iOS-style queue (experimental)": Flyover stand-ins, fade and empty-area pruning follow iOS VectorKit 24B156 type-75 code (REA/Ghidra + ipsw).
- Stand-ins (FlyoverCompleteTileDataLogic::addFallbackData 0x1b744b330): for a missing tile try its children 1-2 levels finer first (known-empty children skipped, all others must be loaded), then its parent at the same step, up to 3 levels; last resort a related tile drawn last frame. "Current Flyover loader" keeps parent-only stand-ins.
- Fade (runBeforeLayoutAtVariableRate 0x1b7450f54): new tile alpha clamp(2t), replaced tile alpha clamp(2-2t) over live key TESTAPP_IOS_FADE_MS (default 100 ms; iOS time unit = seconds is unverified). Current keeps 250 ms. Live key TESTAPP_IOS_CHILD_LEVELS (2, 0 = off).
- Empty areas (RasterTileResourceDecoder::decode 0x1b723fb88 4-byte marker -> createLayerData LRU tile->parent -> FlyoverTileDataLogic 0x1b6fc0384 drops pending requests at/below it): a tile that comes back empty AND has no style-100 height-index cell under it marks its whole subtree empty; queued and future requests inside it are dropped. Live key TESTAPP_IOS_EMPTY_CACHE (1024 tiles, 0 = off; iOS capacity unknown).
- Checked, no change needed: iOS turns type 75 on only in hybrid engine modes built with the flyover flag (createMode cases 8/9) = this app's Flyover button; iOS creates the type-75 requester with its second-request flag +0x14 = 0 (World::World 0x1b6891edc), i.e. one request type, as the app already does.
- Frame summary adds type75Fallback, emptySubtrees and prunedPending. Phone look not yet checked.

## 2026-12-03 street names laid out like iOS (branch claude/road-label-ios-path)
- Street names are now drawn letter-by-letter along their own road (RoadLabelPath), instead of one straight word turned to a single road segment.
- iOS rules from VectorKit 24B156 (REA/Ghidra): reading direction = normalize(3 tangents over the word + 3 x chord) (findLineLayoutDirection); a name is hidden when it runs off its road, or when neighbouring letters' road directions differ by more than dot 0.8 (<=3 letters) / 0.6 (>=4 letters) (placeGlyphsOnRoadPath). Fixes names tilting across bends when zoomed out and highway names lying across the highway.
- Replaces the hand-made diagonal-fit gate (RoadLabelReadability, live keys TESTAPP_LABEL_AXIS_EPS_DEG / TESTAPP_LABEL_DIAGONAL_FIT). New live keys TESTAPP_LABEL_BEND_SHORT 0.8 / TESTAPP_LABEL_BEND_LONG 0.6 (<=0 disables).
- Decoded-tile cache format 8 -> 9 (labels keep their road polyline); old caches re-decode once. Host test: RoadLabelPathHostTest 13/13. Phone look not yet checked.

## 2026-12-01 build 20 (perf20)
- Log uploader: retries on the default network, keeps failed batches, shows the exact upload error once, and reports it when uploads recover (failures were silently dropped).

## 2026-12-01 build 19 (perf19)
- Pinch zoom responds from the first two-finger move (own pinch tracker; Android ScaleGestureDetector had a ~25-27 mm minimum span + slop dead zone during which the map did nothing).

## 2026-12-01 build 18 (perf18)
- Pan glide now uses Apple's MapKit/VectorKit dynamic animation: glide only above 200 pt/s, per-axis decay 0.995 per ms (flat map), stop below 10 pt/s (replaces Android OverScroller).

## 2026-12-01 build 17 (perf17)
- Port Apple GeoServices curve LOD (_createLOD/lineArcSplineFlatten/quadraticBezierFlatten): curved roads/polygons now decode instead of failing with "curve LOD stage not implemented".
- GPU tile cache bounded by 192 MB instead of 64 tiles (fewer re-uploads when panning back).

## 2026-12-01 build 16 (perf16)
- Per-mesh vertex array objects: each draw binds one VAO instead of re-specifying the vertex layout (fewer GL calls per draw).

## 2026-12-01 build 15 (perf15)
- Lower per-draw CPU cost: no glGetError per draw (once per frame instead); stencil/colour-mask/cover-mode state only sent when it changes.

## 2026-12-01 build 14 (perf14)
- Fix: roads missing for ~10 s+ after reopening (road styles were only loaded on the network-decode path; decoded-cache tiles never loaded them).
- Tile cross-fade restored behind NativeGpuRenderer.TILE_FADE (default false).

## 2026-12-01 build 13 (perf13)
- Max zoom raised from 64 to 256*density to match Apple VKCameraController maximumZoomLevel 21 (REA VectorKit); overzooms deepest tile level.

## 2026-11-30 18:35 UTC — Native coverage test APK build

- Parent-verified Android debug build succeeded: Java21; android/gradlew --no-daemon --max-workers=1 -p renderer-core/android-demo :app:assembleDebug. Build log: ../codex-review/coverage-build-20261130.log.
- Canonical APK: ../native-map-debug.apk; demo copy: android-demo/native-map-debug.apk. Size 4273877 bytes; SHA256 fcaea5615d130b8486c1b3d809700d55917daf484fdccd0a00e4b6bfcc1cb9c0. Package com.iosmaps.renderer.demo v1/0.1, min26/target36. Signature verification and NativeCoverage_select JNI export inspection passed for all four packaged ABIs.
- HTTPS delivery returned HTTP200 and identical bytes: https://204-168-163-118.sslip.io/trackers/static/native-map-coverage-20261130.apk. Host verifier passed five actual fixtures. Android UI, installation and performance acceptance remain unperformed; full native per-layer scheduling remains unfinished.
- No source edits this turn. No commit/finalize: shared untracked scaffold is outside this bookkeeping scope; generated APK is over the 1 MB commit limit.


## 2026-11-30 18:55 UTC — Coverage lag source candidate; runtime acceptance pending

- Source-only candidate: android-demo/app/src/main/java/com/iosmaps/renderer/demo/TileStore.java memoizes coverage by requested keys and dataGeneration, invalidating on new data/close; NativeMapView.java merges only adjacent rectangles with matching geometry/key/world-copy. Baselines: ../codex-review/lag-fix-baseline.
- Parent reports eight Java files parsed and exact diff reviewed. These edits have no Android compilation or runtime fix proof; missing-tile cause remains unresolved. No APK produced for this step.
- User correction requires complete command research and box tests before phone UI. No-UI capture/access/SFTP preflight passed with15 hashed payload files and a finite2-second idle Perfetto trace; this is not a map reproduction. Full evidence and next step are in VOLUME_TO_STORAGE_JOURNAL.md,2026-11-30 18:55 entry.


## 2026-11-30 19:59 UTC — Tile planning reuse source candidate; Android acceptance pending

- NativeMapView.java coalesces camera/data refreshes into one animation-frame callback; reuses visible placement lists for unchanged XYZ bounds and drawable coverage for the same TileStore coverage plan. Stable row-major coverage keys retain independent center-priority fetch ordering. Attach/detach callback cleanup and provider-change cache invalidation included; TileStore.java unchanged.
- Parent reports ParseJava parsed all eight Java files, actual diff/callers reviewed, drawing/style/gesture tail unchanged and no trailing whitespace. Parsing does not establish Android type correctness, runtime behavior, GPU resource reuse or resolution of the measured 392 ms graphics stall. No APK/Android compilation or Redroid/UI/timing check performed for this candidate; smoothness goal remains incomplete.
- Source SHA256 dbdfebb2d5d99a8755d1c869ddc302b880e41b0a80d8b6297583f2642dff1f2b. Baseline/review patch: ../codex-review/tile-reuse-20261130/NativeMapView.java.before and tile-reuse.patch. No commit/finalize: shared untracked scaffold; source-only acceptance pending.


## 2026-11-30 20:03 UTC — Tile planning reuse Android debug build; runtime pending

- Parent-verified session96277/36b2e7 completed exit0: BUILD SUCCESSFUL40s,43 tasks,12 executed/31 up-to-date, all four ABIs. NativeMapView.java SHA256 dbdfebb2d5d99a8755d1c869ddc302b880e41b0a80d8b6297583f2642dff1f2b; no product source changes this turn.
- Canonical ../native-map-debug.apk and android-demo/native-map-debug.apk copied and hash-verified (fddabc):4273877 bytes, SHA256062f204a61ef13232efd142bb4919a10009fa585b309b3849590a1ff63ee3544. apksigner passed with signer546d860da2ea86704965aedc65fdf95a2e5cdbf6c0ff8aa365a8cbd006910154; package com.iosmaps.renderer.demo, min26/target36, launcher MapActivity.
- Android compilation passed; actual renderer UI, performance, complete tiles and smoothness acceptance remain UNVERIFIED. Runner storage authorization pending; artifact not published/offered for installation. No commit/finalize while runtime acceptance is pending; generated APK exceeds1MB and is not staged.


## 2026-11-30 20:38 UTC — Tile planning candidate tested; smoothness acceptance failed

- Parent exercised baseline and candidate through actual input swipes and personally viewed loaded/panned screenshots on isolated data-volume Redroid15 (2CPU/2GiB/no-swap,1080x2400dpi420,software GPU). Physical phone untouched; source unchanged. Candidate SHA256062f204a61ef13232efd142bb4919a10009fa585b309b3849590a1ff63ee3544 remains installed on owned codex-tile-lag-15.
- Both rendered real map data with normal status; opaque colored rectangles and uncovered post-pan regions remain. Complete tile coverage is unproven. gfxinfo after four real swipes: baseline11/11janky,p50700ms,p901000ms; candidate10/10janky,p50750ms,p901200ms. Both fail smoothness. Single paired run, different final positions/coverage and software GPU/caps do not establish causal regression or physical-phone behavior.
- Initial map crop raw RGBA bytes differ in297channel bytes of8683200; no pixel-identity claim. Earlier PIL getbbox=None identity inference superseded. No app crash observed in captured crash buffers. Source coalescing is insufficient; goal incomplete, not fixed/not ready to ship. Next is three-search investigation of repeated tile drawing/resources within allowed tile-rendering code. No commit/finalize or shipment; runner preserved. Full parent receipts: VOLUME_TO_STORAGE_JOURNAL.md,2026-11-30 20:38 entry.


## 2026-11-30 21:01 UTC — Host static retained GLES buffer unit; app integration incomplete

- Added retained_gpu_buffer.hpp and verify_retained_gpu_buffer.cpp: static CPU byte ownership, retained GL buffer, explicit dirty-range uploads, clean reuse, context-loss/release ownership. Parent strict C++17 syntax/warnings and native Linux EGL/GLES executable checks passed.
- Parent-tested all three real captured vertex pools: 51+841+14001=14893 vertices, byte-exact mapped readback, 60 clean zero-upload reuses per pool, 8-byte dirty update, context destruction/recreation, eviction/recreate and invalid-range rejection. Driver: OpenGL ES3.2 Mesa25.2.8 llvmpipeLLVM20.1.2 software. Evidence: ../codex-review/tile-gpu-probe/result.txt and provenance.json.
- Host buffer correctness only: no actual draw/UI/performance proof, Android integration/build/install or phone testing. NativeMapView unchanged; Canvas drawing remains. Smoothness incomplete. Next integrate drawing with existing styles/clips and dynamic camera data, then authorized APK/Redroid acceptance. Current-turn Android/APK compile gate preserved; no finalize or commit.


## 2026-11-30 21:27 UTC — Retained tile GPU source integrated; Android acceptance pending

- Source integration routes worker-prepared immutable contour vertices through GLSurfaceView NativeGpuRenderer and six JNI methods to TileGpuRenderer retained buffers. Camera/style/clip uniforms remain separate; existing layers/formulas retained. GL-thread resources use LRU32 plus current pins and confirmed-context-loss abandon. This does not claim exact Apple shader equivalence.
- Parent reports all10 Java files parsed only, actual JNI strict host C++ syntax passed, manifest XML/whitespace and exact diff reviewed. Same app TilePath exporter and native renderer ran on Mesa llvmpipe for all3 real captured pools14893vertices:16px pan,0pixel mismatches,0vertex upload bytes on second draw. Visible pixels310/7934/122833; initial uploads6120/193800/738660bytes. Evidence: ../codex-review/tile-gpu-integration-test/results.txt, provenance.json and three diagnostic PPMs, not app screenshots.
- Parent reports retained-buffer regression passed all3pools,60clean reuses,8byte update, invalid-range rejection, context recreation, eviction and readback. No Android compile/link/install/EGL-window/UI/seam/lifecycle/performance proof; smoothness incomplete. Previous installed APK jank results do not describe this unbuilt source. Next authorized APK build then same Redroid pan comparison; no physical-phone tests/new decompile. No commit/finalize while Android verification remains incomplete.


## 2026-11-30 22:08 UTC — Retained GPU APK compiled and delivered; smoothness incomplete

- Parent build session8526/result9b8439 passed: BUILD SUCCESSFUL36s,43tasks,18executed/25up-to-date, all4ABIs. Canonical ../native-map-debug.apk and android-demo/native-map-debug.apk:5096574bytes, SHA25675034dd8f9754845ac2fad0e051527d7fc3b901266f31c3206209b0410ced245. apksigner passed; packagecom.iosmaps.renderer.demo version1/0.1 min26target36 GLES3 launcherMapActivity. No source edits this turn.
- Parent installed and cold-launched on owned mounted Redroid15, viewed actual map, and exercised four real pan swipes with changed screenshots and empty before/after crash buffers. Preexisting yellow/green rectangles remain. Zoom tap does not establish zoom behavior. SurfaceFlinger15Hz active/render rate and separate SurfaceView mean old HWUI gfxinfo cannot establish new GL smoothness; smoothness/complete coverage remain UNVERIFIED.
- HTTP200 download matches canonical SHA: https://204-168-163-118.sslip.io/trackers/static/native-map-gpu-20261130.apk. Correct static directory is /root/agent-work/projects/tracker-bridge/static; no server configuration changed. Next measure separate GL surface frame timing under controlled Redroid pan; no physical-phone tests/new decompile. Full receipts in VOLUME_TO_STORAGE_JOURNAL.md2026-11-30 22:08. No finalize/commit while acceptance incomplete; APK exceeds1MB and is not staged.


## 2026-11-30 22:46 UTC — Yellow material partition source correction and bounded neighbour prefetch

- Parent host evidence: preserve native triangle-order logical submesh groups and resolve material ranges/polyline bases. Same raw style58 tile12/1205/1539 changes sand coverage from153triangles/area1.0 to16triangles/area0.0000315345823764801; all prior material multiplicities preserved/recovered. Total decoded bytes increase7201440→7906272. Host app TilePath/native renderer diagnostic coverage253952→10pixels, pan0mismatches/0reuploads; this is not Android/full-map visual proof. Evidence/baselines: ../codex-review/tile-yellow-diagnosis.
- Visible-first one-tile border uses spare capacity within existing32-slot cache; serial fetch retained and offscreen arrivals/failures suppress status/frame callbacks. Parent planner probe:15visible32requested, eastneighbours0/5→5/5, priority/uniqueness/budget checks passed. No measured device arrival/FPS claim.
- Parent reports strict C++ syntax, all11Java parse, Java planner probe, realz15/z17 decode and diff checks passed; standard/road outputs and z15surface byte-identical. No Android/APK build this turn; installed/public75034dd8APK unchanged. Next authorized compile and actual Redroid yellow/pan/new-tile test; smoothness goal incomplete. No finalize/commit while APK/runtime acceptance remains pending. Full receipts: VOLUME_TO_STORAGE_JOURNAL.md,2026-11-30 22:46.


## 2026-11-30 22:55 UTC — Material partition/prefetch APK compiled, published and smoke checked

- 2026-11-30 22:55 — Parent build e06dfc passed assembleDebug: BUILD SUCCESSFUL38s,43tasks,14executed/29up-to-date. Canonical ../native-map-debug.apk and android-demo/native-map-debug.apk are5110974bytes, SHA256bd0f76eb515136b8e4190fc93a077bf4d459bc186b0b5f6e69a5d308ff66b179. fde81f signature passed, signer546d860da2ea86704965aedc65fdf95a2e5cdbf6c0ff8aa365a8cbd006910154; packagecom.iosmaps.renderer.demo min26target36. No source edits this turn.
- 2026-11-30 22:55 — Parent installed and cold-launched on owned Redroid15(Status ok1257ms), exercised two real opposite pan swipes and viewed prefetch-loaded.png/prefetch-pan.png. Yellow whole-tile rectangle absent in observed area; initial corners empty and pan frame filled. Both captured crash-buffer reads empty. No physical-phone actions; retained codex-tile-lag-15 runner, no REA changes.
- 2026-11-30 22:55 — HTTPS200 download matches canonical hash: https://204-168-163-118.sslip.io/trackers/static/native-map-prefetch-20261130.apk. Smoothness/frame timing/new-tile arrival speed remain UNVERIFIED. Next measure actual GLSurfaceView timing and tile arrival; HWUI does not establish map FPS. Full receipts in VOLUME_TO_STORAGE_JOURNAL.md2026-11-30 22:55. No finalize/commit: no source unit changed and APK exceeds1MB.

## 2026-12-01 01:15 UTC — Smooth pan/zoom + fast tile loading (MapLibre-style), instrumented perf build (Claude)

- Loader: TileStore runs 6 tile workers in priority order (visible centre-first, then zoomed-out z-4 prefetch, then border), byte-sized cache; NativeTileClient is thread-safe and keeps a 200 MB raw-tile disk cache. Box reproduction with real tiles: 4.03 s → 0.18 s to fill 20 keys (iosmaps-perf/loadbench.py).
- Gestures: fling after swipe; 300 ms eased zoom (MapLibre default curve) for double tap and +/−.
- Renderer: opaque strokes and triangle meshes draw directly (no per-draw full-screen stencil clear/cover quad); host GL check pixel-identical; GPU cache 64.
- DEBUG trace (to strip after diagnosis): DiagLog → imelog path /imelog/iosmaps-renderer-perf.
- APK SHA256 9c71c4688c9d05101991520fca03ef9b897333119ddbee97a3b9c32e19e03c21, signer 546d86…, https://204-168-163-118.sslip.io/trackers/static/native-map-perf-20261201.apk. Gradle build passed; device run NOT done. Journal: ../docs/RENDERER_PERF_JOURNAL.md.

## 2026-12-01 01:25 UTC — Perf build 2 from the phone trace (Claude)

- Trace (OnePlus CPH2583): connection reuse already works (first requests ~220 ms, then ~25 ms); decoding was the bottleneck (avg 223 ms, max 1323 ms/tile); frame spikes 40–144 ms on new-tile uploads.
- NativeMapGeometry bulk float reads (box: s58 read 78 → 11 ms, identical output); decode skipped for tiles the camera left; workers at background priority; z-2 and z-4 prefetch; no fling after a pinch; one less JNI copy; 2 MB/frame GPU upload budget.
- APK SHA256 19b6befe3b22a982ee6ed9591940c23964ab56044b8f3b57f8d85b3c410d6123 (signer 546d86…), https://204-168-163-118.sslip.io/trackers/static/native-map-perf2-20261201.apk. Gradle build passed; device run pending.

## 2026-12-01 01:28 UTC — Perf build 3: compact indexed GPU geometry + MSAA cap (Claude)

- MapLibre-style vertex packing: 12-byte vertices (was 20) and index buffers for strokes (4 shared corners per quad instead of 6 copies). Real road tile 4.24 MB → 2.12 MB; host GL render of the real biggest road group: 0 pixels different.
- MSAA capped at 4x (was the maximum the phone offers); choice logged ("egl msaa chosen=").
- APK SHA256 7a133f53d8ed3fcbcf284d0c07736249d073739f5ee83ae409022d7698aaee29 (signer 546d86…), https://204-168-163-118.sslip.io/trackers/static/native-map-perf3-20261201.apk. Gradle build passed; device run pending.

## 2026-12-01 01:40 UTC — Perf build 4: optimised native decoder + permanent cache (Claude)

- Root cause of slow decoding: debug build compiled the native decoder at -O0. Now -O2 for the iosmaps_renderer target (box: 700-800 ms -> ~100 ms on a real tile, identical output).
- Permanent cache in filesDir: raw tiles (256 MB) + decoded GPU-ready tiles (512 MB, NMG1 format, host round trip identical); camera restored on cold start; manifest zoom levels persisted.
- Stencil draws clear only their own screen rectangle (host GL: 0 px diff). Trace adds nativeMs/javaMs split and UI-thread ms.
- APK SHA256 aad9eb2fe3de6becc673b4e894d6d8eb9ac63293b61b0f03ce3ccdf9c46ebce3 (signer 546d86…), https://204-168-163-118.sslip.io/trackers/static/native-map-perf4-20261201.apk. Device run pending.

## 2026-12-01 01:55 UTC — build 5 (native-map-perf5-20261201.apk, sha256 b5eb1dd9…)
- Failed tiles log the exception class + origin; auth rejections carry HTTP status/style/tile (was "Tile unavailable: null").
- 10 s retry back-off no longer erased when the wanted set changes.
- Closed fill contours skip the duplicate closing point (no zero-area triangle; ~10% less vertex data on a real tile).
- Tiles reach the screen before their disk-cache write; fallback tiles arriving offscreen trigger a redraw.

## 2026-12-01 02:05 UTC — build 6 (native-map-perf6-20261201.apk, sha256 7e1e6f1b…)
- New tiles are uploaded to the GPU path by path, at most ~2 MB per frame across all tiles (was a whole tile, up to 5.4 MB, in one frame).

## 2026-12-01 ~01:58 UTC — build 7 (native-map-perf7-20261201.apk, sha256 f1048805…)
- Fix: GPU upload now happens when a piece is added (inside the per-frame budget), not on its first draw; pieces first
  drawn at a later zoom no longer upload in the middle of an already-loaded tile's frame.
- Debug: one-time GPU upload benchmark (256 KB-8 MB), per-frame upload / masked / direct draw time, late-upload and
  eviction counters, build number in the log.

## 2026-12-01 02:03 UTC — build 8 (native-map-perf8-20261201.apk, sha256 64c2eb1b…)
- Phone GPU test (build 7) showed 8 MB uploads take under 1 ms, so the per-frame upload limit is now 4 ms of measured
  time instead of 2 MB of data. Log adds pieces and KB uploaded per frame.

## 2026-12-01 02:16 UTC — build 9 (native-map-perf9-20261201.apk)
- New tiles that replace visible map (zoom detail changes, fallback swaps) cross-fade in over 300 ms instead of popping.
  Drawn opaque offscreen then blended, so road casings never show through. Tiles panning in from off-screen are instant.

## 2026-12-01 ~02:30 UTC — build 11 (native-map-perf11-20261201.apk)
- Removed the tile cross-fade (builds 9-10): phone log showed up to 108 ms extra per frame while zooming.

## 2026-12-01 ~02:35 UTC — build 12 (native-map-perf12-20261201.apk)
- No flash on tile switch: while a newly chosen tile is still uploading, the tiles that were on screen there keep drawing.

## 2026-12-01 — Flyover satellite-3D slice 1 (textured mesh, host-verified)
- Added `verify_flyover_render.cpp`: standalone host-EGL verifier that renders one decoded authentic iOS-27 Apple
  Flyover tile's textured mesh (de-indexed mesh-xyz/uv + atlas RGBA) top-down to a PPM. Proves the textured-mesh GL
  pass + atlas sampling + local-metre placement before on-device/TileGpuRenderer integration.
- Verified: tile s98_z20_x188822_y411346_h0 (2543 tris) renders the real Vegas photo plate, correct orientation.
- Atlas RGBA under flyover-assets/s1/ (HEIC->RGBA via /tmp/iosmaps-claude/s1_prep.py). Status: host-verified; on-device UNVERIFIED.
- 2026-12-01 Flyover slice 2 (triangle-splat pass): verify_flyover_render.cpp now also draws splat-xyz + splat-material20
  RGBA as alpha-blended vertex-colour tris over the mesh. Verified: 1086 splats align with the mesh (green canopy on the
  tree median). Flat-shaded (per-splat size/orientation floats unused). Host-verified; on-device UNVERIFIED.
- 2026-12-01 Flyover tilt (makes 3D visible): verify_flyover_render.cpp gained a tilted perspective camera
  (perspectiveMat/lookAtMat/mul4, world up=(0,0,-1) proven from geography.py, default 40 deg elevation argv[6], depth test).
  Verified on building tile x188823_y411348_h0: the Apple building stands up, photo-textured + storefront signage + palm splats.
  Host-verified; on-device UNVERIFIED. Roof edge spiky (flat splats, later refine).
- 2026-12-01 Flyover slice 3 (multi-tile scene): build_scene.py places all 8 decoded tiles into one ENU frame via the
  reference geography.world_positions, groups mesh by atlas. New verify_flyover_scene.cpp renders the whole tilted Vegas
  block (8 atlases, 27256 tris + 14838 splats). Verified: HORSESHOE tower + Paris-LV rooftop pool, coherent block. Host-verified.
