# Native renderer core

The first implemented unit is the platform-independent C++17 XY vertex decoder.
`native_tile.hpp` is its public interface. It consumes decompressed native iOS
tag20 chapters and owns the returned vertices and shape ranges. Input bytes need
only remain alive during decoding. Errors throw `DecodeError`; allocation errors
remain standard C++ exceptions. Call on a worker thread when integrated.

The output retains integer coordinates, float32 normalized XY and curve markers.
`end_bit_offset` identifies where the next stage starts; heights are not decoded
by this XY-stage API. It does not claim to decode a complete tile or draw a map.

Authority: GeoServices iOS27.2.1/24B156, REA evidence
`ev_78d884c856ccc77850496e2eaeb21cd490504625923b8afc62ef825ae48be838`
and `ev_ac5031cb6de84365b686194df1e5673618417e5a3641ffa327c746bd194e306a`.
Chapter varuint authority:
`ev_9b83cd908f1ba98fafb082caaa991ffe5ded2db19c5c77f16c098c48b2149e78`.
Bit-varuint authority:
`ev_f1b1d86cf04527529347e3c708595e8476851db0c907323cdc3d9a8493b22c98`.

Safety differences are explicit: unsupported widths and inconsistent final shape
coverage are rejected. No malformed-input equivalence is claimed. Curve geometry
still needs the original LOD stage before drawing. Native style fidelity, height
extensions, full feature assembly and GPU rendering remain unfinished.

Host verification can compile `native_tile.cpp` with `inspect_xy.cpp` using a
C++17 compiler. This is a host executable, not an Android build.

## Live Android host source

`android-demo` is a separate application, ID `com.iosmaps.renderer.demo`. It uses
Android Canvas and native gestures, with no Google Maps SDK or WebView. Drag,
pinch, double-tap and zoom buttons update visible XYZ coverage. A single worker
fetches missing native tiles, decodes them through JNI, and publishes immutable
geometry. The latest viewport replaces unsent work. A bounded LRU retains decoded
tiles; failed requests retry after ten seconds. Destroying the host disconnects
the active request and shuts down its worker. Camera state survives recreation.

`NativeTileClient` obtains a geod manifest, selects the supported native vector
tileset/version and advertised zoom levels, and sends Maps-Tile headers plus the
native authorization token. Credentials remain in memory. HTTP401/403 refreshes
the manifest once. The current renderer draws road and polygon-pool outlines with
explicit inspection colors. It does not yet render Apple styles, labels, point
features, curve LOD or terrain. Unsupported curve pools produce an error instead
of silently displaying incorrectly flattened geometry.

Verification performed: C++17 strict host compilation; all14893 vertices and963
shape ranges compared to retained real-data results; complete response decoding
for native z12/1205/1539 and1206/1539; live HTTP200 plus decoding for z10/301/384 and
z14/4821/6157; Java syntax parsing and manifest XML parsing. Android compilation,
JNI linkage, UI gestures, seams/orientation and lifecycle are not yet verified.

When Android compilation is authorized, the existing project wrapper can target
this independent project with `android/gradlew -p renderer-core/android-demo
:app:assembleDebug` from the repository root. Use the existing mounted SDK/Gradle
configuration. No Android build has been executed for this source.

Host regression command after compiling the two host inspectors:

```
python3 renderer-core/verify_native.py /path/to/inspect_xy /path/to/inspect_tile codex-review/tile-data
```
