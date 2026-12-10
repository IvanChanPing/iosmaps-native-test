#pragma once
// apple_client — Apple map tile server protocol, transport-free (new engine, Claude 2026-12-10).
// Built from engine-keep/KNOWLEDGE.md s1 (what NativeTileClient.java knew), not by porting that file:
//  - parseManifest: the geod manifest protobuf -> token + the tilesets we use (field numbers APPLE, verified by the Java
//    client and box fetches); first matching record per style, with strict wire-overflow rejection.
//  - tileAuth: Base64(HMAC-SHA256(SHA-512("4cjLaD4jGRwlQ9U" + token), version)) per tileset (APPLE).
//  - buildTileRequest: plain URL (query removed, like iOS; Fastly 403s ?flags=) + Maps-Tile-* headers (APPLE).
//  - ServerPause: process-shared per-style back-off; Java caps at 300 s BEFORE jitter (0.8-1.2), then Retry-After.
//  - rawCacheName / planCacheTrim: s<style>_<version>_<z>_<x>_<y>.vmp4, oldest-first trim to 3/4 of budget (OURS).
// HTTP itself is NOT here: who performs the request (Java OkHttp or native) is Wayfinder ticket 09. Pure, host-testable.
// HTTP transport, Retry-After header parsing, manifest refresh/publication and zoom choice are caller responsibilities.
// Verification: test_apple_client.cpp and test_apple_regressions.cpp assert requests locally; no HTTP is sent.
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace iosmaps::apple {
struct Tileset {
    int style = -1, scale = -1, size = -1, requestStyle = -1;
    std::string url, version, auth;     // version = decimal of the u32 id; auth empty for satellite (CDN-signed)
    std::set<int> zooms;
};
struct Manifest {
    std::string token;
    Tileset base, roads, surface, buildings, elevated;   // styles 1 (request style 1), 20, 58, 73, 66; style -1 = absent
    std::map<int, Tileset> satellite;                    // style 7 by scale (1, 2)
    std::string treeModelsVersion, treeMaterialsVersion; // style 59 / 60 asset tilesets (first scale-0 record)
    const Tileset* forStyle(int style) const;
    std::string identity() const;                        // base_roads_surface_buildings versions, "-" when absent
};
struct ManifestError : std::runtime_error { using std::runtime_error::runtime_error; };
Manifest parseManifest(const std::uint8_t* data, std::size_t size);

std::string tileAuth(const std::string& token, const std::string& version);

struct TileRequest { std::string url; std::vector<std::pair<std::string, std::string>> headers; };
TileRequest buildTileRequest(const Tileset& set, int z, int x, int y);
// Purpose: Java fetchSatellite/Cdn.sign parity. Invocation: raster request workers.
// Contract: manifest token and selected style-7 metadata stay together; no Maps-* headers.
// The explicit nonce/time overload permits reproducible tests; production uses secure randomness and wall seconds.
// Verification: deterministic Java cipher oracle and exact request equality in regression tests. Requires libcrypto.
TileRequest buildSatelliteRequest(const Manifest& manifest, int scale, int z, int x, int y,
                                  const std::string& nonce, long long nowSeconds);
TileRequest buildSatelliteRequest(const Manifest& manifest, int scale, int z, int x, int y);

class ServerPause {
public:
    static constexpr long long FIRST_MS = 10000, MAX_MS = 300000, PROBE_WAIT_MS = 2000;
    enum class Admit { Normal, Probe, Paused };
    struct Decision { Admit admit; long long waitMs; };
    // Purpose: serialize one app-wide pause map, exactly like Java PAUSE_LOCK/PAUSES.
    // Invocation: every request admission/answer; releaseProbe in caller exception/cancellation cleanup.
    // Contract: all instances share state; jitter runs under the lock and must not re-enter this class.
    // nowMs is monotonic; arithmetic saturates; jitter must return finite [0,1) and not throw.
    // Verification: concurrent cross-instance probe admission and extreme clocks in regression tests.
    explicit ServerPause(std::function<double()> jitter) : jitter_(std::move(jitter)) {}
    Decision admit(int style, long long nowMs);
    // status = HTTP status; probe = this request was the probe; retryAfterMs = parsed Retry-After (0 if none)
    void answered(int style, int status, bool probe, long long retryAfterMs, long long nowMs);
    void releaseProbe(int style);
    int strikes(int style) const;
private:
    struct State { long long pauseUntil = 0; int strikes = 0; bool probeInFlight = false; };
    static std::map<int, State> s_;
    static std::mutex mutex_;
    std::function<double()> jitter_;
};

std::string rawCacheName(int style, const std::string& version, int z, int x, int y);
struct CacheFile { std::string name; long long size = 0, mtime = 0; };
// Purpose: Java oldest-first .vmp4 trimming. Invocation: disk owner after writes.
// Contract: negative sizes/budget or unrepresentable totals throw; ties preserve input order.
// Without erase, returned names assume successful deletions. With erase, returned names are attempts,
// and only a true callback result reduces the accounted size. Callback exceptions propagate.
// Verification: boundary, suffix, tie and deletion-failure regressions; no filesystem IO here.
std::vector<std::string> planCacheTrim(std::vector<CacheFile> files, long long budget,
                                     const std::function<bool(const std::string&)>& erase = {});
}  // namespace iosmaps::apple
