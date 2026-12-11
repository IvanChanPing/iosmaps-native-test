// camera.cpp — see camera.hpp.
#include "camera.hpp"
#include <algorithm>
#include <cmath>

namespace iosmaps::core {
namespace {
// OURS (labelled): limits until the iOS camera limits are read. 20.99 keeps the data tile level <= 19.
constexpr double kMinZoom = 3.0, kMaxZoom = 20.99;
// MotionEvent.getActionMasked values (android.view.MotionEvent).
constexpr int kDown = 0, kUp = 1, kMove = 2, kCancel = 3, kPointerDown = 5, kPointerUp = 6;
}  // namespace

double CameraState::pixelsPerWorld() const { return 256.0 * std::exp2(zoom) * density; }

Camera::Camera(double cx, double cy, double zoom) { state_.cx = cx; state_.cy = cy; state_.zoom = zoom; clamp(); }

void Camera::setViewport(float widthPx, float heightPx, float density) {
    std::lock_guard<std::mutex> l(mutex_);
    state_.widthPx = widthPx; state_.heightPx = heightPx; state_.density = density > 0 ? density : 1.f;
}

void Camera::clamp() {
    state_.zoom = std::clamp(state_.zoom, kMinZoom, kMaxZoom);
    state_.cx = std::clamp(state_.cx, 0.0, 1.0);
    state_.cy = std::clamp(state_.cy, 0.0, 1.0);
}

bool Camera::setOblique(bool enabled) {
    std::lock_guard<std::mutex> l(mutex_);if(state_.oblique==enabled)return false;
    state_.oblique=enabled;previous_.clear();return true;
}

bool Camera::touch(int action, int count, const int* ids, const float* xs, const float* ys) {
    std::lock_guard<std::mutex> l(mutex_);
    std::vector<Pointer> now;
    for (int i = 0; i < count; ++i) now.push_back({ids[i], xs[i], (ys[i]-state_.heightPx/2)/state_.groundCos()+state_.heightPx/2});
    std::sort(now.begin(), now.end(), [](const Pointer& a, const Pointer& b) { return a.id < b.id; });
    bool sameSet = now.size() == previous_.size() && !now.empty();
    for (std::size_t i = 0; sameSet && i < now.size(); ++i) sameSet = now[i].id == previous_[i].id;
    bool moved = false;
    if (action == kMove && sameSet && state_.widthPx > 0) {
        const double s0 = state_.pixelsPerWorld();
        if (now.size() == 1) {   // pan: the world point under the finger follows the finger
            state_.cx -= (now[0].x - previous_[0].x) / s0;
            state_.cy -= (now[0].y - previous_[0].y) / s0;
        } else {                 // pan + zoom about the centroid of the first two pointers
            const auto centroid = [](const std::vector<Pointer>& p, double& x, double& y) { x = (p[0].x + p[1].x) / 2; y = (p[0].y + p[1].y) / 2; };
            const auto spread = [](const std::vector<Pointer>& p) { return std::hypot(p[0].x - p[1].x, p[0].y - p[1].y); };
            double c0x, c0y, c1x, c1y;
            centroid(previous_, c0x, c0y);
            centroid(now, c1x, c1y);
            const double d0 = spread(previous_), d1 = spread(now);
            const double wx = state_.cx + (c0x - state_.widthPx / 2) / s0, wy = state_.cy + (c0y - state_.heightPx / 2) / s0;
            if (d0 > 1 && d1 > 1) state_.zoom += std::log2(d1 / d0);
            state_.zoom = std::clamp(state_.zoom, kMinZoom, kMaxZoom);
            const double s1 = state_.pixelsPerWorld();
            state_.cx = wx - (c1x - state_.widthPx / 2) / s1;
            state_.cy = wy - (c1y - state_.heightPx / 2) / s1;
        }
        clamp();
        moved = true;
    }
    // Any change of the pointer set (down, pointer down/up, up, cancel) re-anchors: no jump when a finger is added/lifted.
    previous_ = (action == kUp || action == kCancel) ? std::vector<Pointer>{} : now;
    (void)kDown; (void)kPointerDown; (void)kPointerUp;
    return moved;
}

CameraState Camera::snapshot() const { std::lock_guard<std::mutex> l(mutex_); return state_; }

int selectorLevel(double zoom) { return std::clamp(static_cast<int>(std::ceil(zoom - 0.99)), 1, 25); }

int styleZoom(double zoom) { return std::clamp(static_cast<int>(std::floor(zoom - 1.0)), 0, 23); }

std::vector<TileKey> dataTiles(const CameraState& c) {
    std::vector<TileKey> out;
    if (!(c.widthPx > 0) || !(c.heightPx > 0)) return out;
    const int z = std::max(0, selectorLevel(c.zoom) - 1);
    const double n = std::exp2(z), s = c.pixelsPerWorld();
    const double hx = c.widthPx / 2 / s, hy = c.groundHeight() / 2 / s;
    const double maxIndex = n - 1;
    const auto index = [&](double w) { return static_cast<std::uint32_t>(std::clamp(std::floor(w * n), 0.0, maxIndex)); };
    const std::uint32_t x0 = index(c.cx - hx), x1 = index(c.cx + hx), y0 = index(c.cy - hy), y1 = index(c.cy + hy);
    for (std::uint32_t y = y0; y <= y1; ++y)
        for (std::uint32_t x = x0; x <= x1; ++x) out.push_back({z, x, y});
    // Centre-first: fetch order (iOS requests what is under the user first; exact iOS order not read - labelled OURS).
    std::sort(out.begin(), out.end(), [&](const TileKey& a, const TileKey& b) {
        const auto d = [&](const TileKey& t) { const double dx = (t.x + 0.5) / n - c.cx, dy = (t.y + 0.5) / n - c.cy; return dx * dx + dy * dy; };
        return d(a) < d(b);
    });
    return out;
}

void tileScreenRect(const CameraState& c, const TileKey& t, float out[4]) {
    const double n = std::exp2(t.z), s = c.pixelsPerWorld();
    out[0] = static_cast<float>((t.x / n - c.cx) * s + c.widthPx / 2);
    out[1] = static_cast<float>((t.y / n - c.cy) * s + c.heightPx / 2);
    out[2] = static_cast<float>(((t.x + 1) / n - c.cx) * s + c.widthPx / 2);
    out[3] = static_cast<float>(((t.y + 1) / n - c.cy) * s + c.heightPx / 2);
}

void tileTransform(const CameraState& c, const TileKey& t, float out[4]) {
    // Tile-local (u, v), v up: screen x = left + u * size, screen y = bottom - v * size (pixels, y down);
    // clip = screen / extent * 2 - 1 (Vulkan clip y down).
    float r[4];
    tileScreenRect(c, t, r);
    const double size = static_cast<double>(r[2]) - r[0];
    out[0] = static_cast<float>(2.0 * size / c.widthPx);
    out[1] = static_cast<float>(-2.0 * size / c.heightPx);
    out[2] = static_cast<float>(2.0 * r[0] / c.widthPx - 1.0);
    out[3] = static_cast<float>(2.0 * r[3] / c.heightPx - 1.0);
}
}  // namespace iosmaps::core
