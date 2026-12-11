#pragma once
// camera — iOS Maps Core slice 3a (2026-12-10): the flat north-up map camera, finger gestures, and which tiles a view needs.
// World = Web-Mercator unit square, x east, y DOWN (same direction as tile y). Zoom Z is in 256-unit tiles (iOS camera
// tileSize 256): one world unit = 256 * 2^Z points; points * density = pixels.
// Facts (JOURNAL "SLICE 3 FACTS", VectorKit 24B156 REA): FlatTileSelector keeps a 256-unit tile at level L once its projected
// area <= exp2(1.98 - 2 bias) * 256^2 -> top-down L = ceil(Z - 0.99 + bias); data tiles are 512 px (manifest size 2), so the
// data tile is the selector tile's parent (adjustTileForSize, log2(256/512) = -1); style zoom = Z - 1 (currentStyleZoomLevel).
// OURS (labelled): bias0, zoom clamp3..20.99, no antimeridian wrap/bearing/fling; optional45degree orthographic pitch
// is app policy, not established iOS intrinsics. Kotlin forwards raw pointers; Camera applies the one view inverse.
// Thread safety: Camera has its own mutex; touch() runs on the UI thread, snapshot() on the render thread.
#include <cstdint>
#include <mutex>
#include <vector>

namespace iosmaps::core {
struct TileKey {
    int z = 0;
    std::uint32_t x = 0, y = 0;
    bool operator==(const TileKey& o) const { return z == o.z && x == o.x && y == o.y; }
    bool operator!=(const TileKey& o) const { return !(*this == o); }
    bool operator<(const TileKey& o) const { return z != o.z ? z < o.z : x != o.x ? x < o.x : y < o.y; }
    TileKey parent() const { return {z - 1, x >> 1, y >> 1}; }
};

struct CameraState {
    double cx = 0, cy = 0;    // centre, world units
    double zoom = 0;          // Z, 256-unit tiles
    float widthPx = 0, heightPx = 0, density = 1.f;
    // Purpose: one orthographic oblique transform shared by geometry, labels, touches and source demand.
    // Invocation: persisted3D mode; contract:45degrees, no animation, tile projected area never grows.
    // Verification: Actions inverse/coverage assertions and real UI 2D/3D capture phases.
    bool oblique = false;
    float groundCos() const { return oblique ? 0.7071067811865475f : 1.f; }
    float groundHeight() const { return heightPx / groundCos(); }
    float groundTop() const { return (heightPx-groundHeight())/2; }
    double pixelsPerWorld() const;   // 256 * 2^Z * density
};

class Camera {
public:
    Camera(double cx, double cy, double zoom);
    void setViewport(float widthPx, float heightPx, float density);
    bool setOblique(bool enabled);
    // MotionEvent: action = getActionMasked(); the arrays hold the pointers that are DOWN after this event (Java leaves out
    // the pointer lifted by ACTION_POINTER_UP; ACTION_UP / ACTION_CANCEL send none). Returns true when the camera moved.
    bool touch(int action, int count, const int* ids, const float* xs, const float* ys);
    CameraState snapshot() const;

private:
    struct Pointer { int id; float x, y; };
    mutable std::mutex mutex_;
    CameraState state_;
    std::vector<Pointer> previous_;
    void clamp();
};

int selectorLevel(double zoom);                      // clamp(ceil(Z - 0.99), 1, 25), bias 0
int styleZoom(double zoom);                          // floor(Z - 1) clamped 0..23 (slice 3a: integer; iOS uses 1/8 steps)
std::vector<TileKey> dataTiles(const CameraState&);  // level selectorLevel-1, covering the view, centre-first
// Tile (z,x,y) -> clip transform for map.vert: clip = tilePos * scale + offset (tile y up, clip y down). Doubles inside.
void tileTransform(const CameraState&, const TileKey&, float out[4]);
// Tile square in logical ground-plane pixels before oblique compression (x0,y0,x1,y1), unclipped.
void tileScreenRect(const CameraState&, const TileKey&, float out[4]);
}  // namespace iosmaps::core
