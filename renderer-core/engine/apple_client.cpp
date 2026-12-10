// apple_client.cpp — see apple_client.hpp. Rules from engine-keep/KNOWLEDGE.md s1.
#include "apple_client.hpp"
#include "apple_crypto.hpp"
#include "apple_url.hpp"
#include <algorithm>
#include <cmath>
#include <climits>

namespace iosmaps::apple {
namespace {
// Purpose: bounded strict wire parsing without Java's raw-varint truncation.
// Invocation: every manifest/record/version/coverage field; unknown groups are skipped iteratively.
// Contract: nonzero uint32 tags, uint64 payloads, signed-int length domain; no recursive group stack.
// Verification: malformed corpus at every nesting level, valid/mismatched groups and real manifest.
struct Pb {
    const std::uint8_t* d; std::size_t n, p = 0;
    bool more() const { return p < n; }
    std::uint64_t varint() {
        std::uint64_t v = 0;
        for (int s = 0; s < 70; s += 7) {
            if (p >= n) throw ManifestError("manifest varint truncated");
            const std::uint8_t b = d[p++];
            if (s == 63 && b > 1) throw ManifestError("manifest varint overflow");
            v |= std::uint64_t(b & 127) << s;
            if (b < 128) return v;
        }
        throw ManifestError("manifest varint too long");
    }
    std::uint32_t tag() {
        const auto value = varint();
        if (value > UINT32_MAX || (value >> 3) == 0) throw ManifestError("manifest invalid tag");
        return static_cast<std::uint32_t>(value);
    }
    std::pair<const std::uint8_t*, std::size_t> bytes() {
        const auto len = varint();
        if (len > INT_MAX || len > n - p) throw ManifestError("manifest field truncated/oversized");
        const auto r = std::make_pair(d + p, static_cast<std::size_t>(len));
        p += static_cast<std::size_t>(len);
        return r;
    }
    void skip(std::uint32_t tagValue) {
        const int wire = tagValue & 7;
        if (wire == 0) varint();
        else if (wire == 1) { if (n - p < 8) throw ManifestError("manifest truncated"); p += 8; }
        else if (wire == 2) bytes();
        else if (wire == 3) {
            std::vector<std::uint32_t> groups{tagValue >> 3};
            while (!groups.empty()) {
                if (!more()) throw ManifestError("manifest group truncated");
                const auto next = tag();
                if ((next & 7) == 3) groups.push_back(next >> 3);
                else if ((next & 7) == 4) {
                    if ((next >> 3) != groups.back()) throw ManifestError("manifest group mismatch");
                    groups.pop_back();
                } else skip(next);
            }
        }
        else if (wire == 5) { if (n - p < 4) throw ManifestError("manifest truncated"); p += 4; }
        else throw ManifestError("manifest wire type");
    }
};
// Purpose: readStringRequireUtf8 parity for token and URL fields. Invocation: parser strings.
// Contract: reject overlong forms, surrogates, truncation and values above U+10FFFF.
// Verification: scalar boundary and invalid sequence corpus in regression tests.
std::string str(std::pair<const std::uint8_t*, std::size_t> b) {
    for (std::size_t i = 0; i < b.second;) {
        const auto lead = b.first[i++];
        if (lead < 0x80) continue;
        unsigned count; std::uint32_t value, minimum;
        if (lead >= 0xc2 && lead <= 0xdf) { count = 1; value = lead & 31; minimum = 0x80; }
        else if (lead >= 0xe0 && lead <= 0xef) { count = 2; value = lead & 15; minimum = 0x800; }
        else if (lead >= 0xf0 && lead <= 0xf4) { count = 3; value = lead & 7; minimum = 0x10000; }
        else throw ManifestError("manifest invalid UTF-8");
        if (count > b.second - i) throw ManifestError("manifest truncated UTF-8");
        while (count--) {
            const auto c = b.first[i++];
            if ((c & 0xc0) != 0x80) throw ManifestError("manifest invalid UTF-8 continuation");
            value = (value << 6) | (c & 63);
        }
        if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
            throw ManifestError("manifest invalid UTF-8 scalar");
    }
    return std::string(reinterpret_cast<const char*>(b.first), b.second);
}
bool endsWith(const std::string& s, const std::string& t) { return s.size() >= t.size() && s.compare(s.size() - t.size(), t.size(), t) == 0; }
}  // namespace

const Tileset* Manifest::forStyle(int style) const {
    const Tileset* t = style == 1 ? &base : style == 20 ? &roads : style == 58 ? &surface : style == 73 ? &buildings
                     : style == 66 ? &elevated : nullptr;
    return t && t->style >= 0 ? t : nullptr;
}
std::string Manifest::identity() const {
    auto v = [](const Tileset& t) { return t.style < 0 ? std::string("-") : t.version; };
    return base.version + "_" + v(roads) + "_" + v(surface) + "_" + v(buildings);
}

std::string tileAuth(const std::string& token, const std::string& version) {
    const std::string salted = "4cjLaD4jGRwlQ9U" + token;
    const auto key = crypto::sha512(reinterpret_cast<const std::uint8_t*>(salted.data()), salted.size());
    const auto mac = crypto::hmacSha256(key.data(), key.size(), reinterpret_cast<const std::uint8_t*>(version.data()), version.size());
    return crypto::base64(mac.data(), mac.size());
}

Manifest parseManifest(const std::uint8_t* data, std::size_t size) {
    if (size > INT_MAX || (!data && size)) throw ManifestError("invalid manifest buffer");
    Manifest m;
    std::vector<std::pair<const std::uint8_t*, std::size_t>> records;
    bool haveToken = false;
    Pb top{data, size};
    while (top.more()) {
        const auto tag = top.tag();
        const int field = static_cast<int>(tag >> 3), wire = static_cast<int>(tag & 7);
        if (field == 2 && wire == 2) records.push_back(top.bytes());            // tag 18
        else if (field == 30 && wire == 2) { m.token = str(top.bytes()); haveToken = true; }   // tag 242
        else top.skip(tag);
    }
    if (!haveToken) throw ManifestError("manifest lacks authorization token");
    bool baseFound = false;
    for (const auto& rec : records) {
        Tileset t;
        bool haveUrl = false;
        std::vector<std::pair<const std::uint8_t*, std::size_t>> versions;
        Pb r{rec.first, rec.second};
        while (r.more()) {
            const auto tag = r.tag();
            const int field = static_cast<int>(tag >> 3), wire = static_cast<int>(tag & 7);
            if (field == 1 && wire == 2) { t.url = str(r.bytes()); haveUrl = true; }
            else if (field == 3 && wire == 0) t.style = static_cast<int>(static_cast<std::uint32_t>(r.varint()));
            else if (field == 5 && wire == 2) versions.push_back(r.bytes());
            else if (field == 6 && wire == 0) t.scale = static_cast<int>(static_cast<std::uint32_t>(r.varint()));
            else if (field == 7 && wire == 0) t.size = static_cast<int>(static_cast<std::uint32_t>(r.varint()));
            else if (field == 16 && wire == 0) t.requestStyle = static_cast<int>(static_cast<std::uint32_t>(r.varint()));
            else r.skip(tag);
        }
        auto firstVersionId = [&](bool& ok, bool coverage) {
            std::uint32_t id = 0; ok = false;
            Pb v{versions[0].first, versions[0].second};
            while (v.more()) {
                const auto tag = v.tag();
                if ((tag >> 3) == 1 && (tag & 7) == 0) { id = static_cast<std::uint32_t>(v.varint()); ok = true; }
                else if (coverage && (tag >> 3) == 2 && (tag & 7) == 2) {
                    const auto reg = v.bytes();
                    Pb g{reg.first, reg.second};
                    int lo = -1, hi = -1;
                    while (g.more()) {
                        const auto gt = g.tag();
                        if ((gt >> 3) == 5 && (gt & 7) == 0) lo = static_cast<int>(g.varint());
                        else if ((gt >> 3) == 6 && (gt & 7) == 0) hi = static_cast<int>(g.varint());
                        else g.skip(gt);
                    }
                    if (lo >= 0 && hi >= lo && hi <= 30) for (int z = lo; z <= hi; ++z) t.zooms.insert(z);
                } else v.skip(tag);
            }
            return id;
        };
        // Tree asset tilesets: first scale-0 record of style 59 / 60, version only.
        if ((t.style == 59 && m.treeModelsVersion.empty()) || (t.style == 60 && m.treeMaterialsVersion.empty())) {
            if (t.scale == 0 && !versions.empty()) {
                bool ok; const auto id = firstVersionId(ok, false);
                if (ok) (t.style == 59 ? m.treeModelsVersion : m.treeMaterialsVersion) = std::to_string(id);
                continue;
            }
        }
        const bool isBase = !baseFound && t.style == 1 && t.requestStyle == 1;
        const bool isRoads = m.roads.style < 0 && t.style == 20;
        const bool isSurface = m.surface.style < 0 && t.style == 58;
        const bool isBuildings = m.buildings.style < 0 && t.style == 73;
        const bool isElevated = m.elevated.style < 0 && t.style == 66;
        const bool isSatellite = t.style == 7 && (t.scale == 1 || t.scale == 2);
        if (!isBase && !isRoads && !isSurface && !isBuildings && !isElevated && !isSatellite) continue;
        if ((!isSatellite && t.scale != 0) || t.size != 2 || !haveUrl || versions.empty()) continue;
        detail::parseAppleUrl(t.url);
        t.zooms.clear();
        bool ok; const auto id = firstVersionId(ok, true);
        if (!ok || t.zooms.empty()) throw ManifestError("tileset lacks version/zooms");
        t.version = std::to_string(id);
        if (isSatellite) { m.satellite.emplace(t.scale, t); continue; }
        t.auth = tileAuth(m.token, t.version);
        if (isRoads) m.roads = t;
        else if (isSurface) m.surface = t;
        else if (isBuildings) m.buildings = t;
        else if (isElevated) m.elevated = t;
        else { m.base = t; baseFound = true; }
    }
    if (!baseFound) throw ManifestError("no supported base vector tileset");
    return m;
}

TileRequest buildTileRequest(const Tileset& set, int z, int x, int y) {
    if (set.style == 7) throw ManifestError("satellite requires manifest-token CDN builder");
    TileRequest r;
    const auto url = detail::parseAppleUrl(set.url);
    r.url = url.hasQuery ? url.text.substr(0, url.queryAt) : url.text;
    r.headers = {{"Maps-Tile-X", std::to_string(x)}, {"Maps-Tile-Y", std::to_string(y)}, {"Maps-Tile-Z", std::to_string(z)},
                 {"Maps-Tile-Style", (url.hasQuery ? url.query + "&" : "") + "style=" + std::to_string(set.style) +
                                     "&size=2&scale=0&v=" + set.version},
                 {"Maps-Auth-Token", set.auth}};
    return r;
}

std::map<int, ServerPause::State> ServerPause::s_;
std::mutex ServerPause::mutex_;
ServerPause::Decision ServerPause::admit(int style, long long nowMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    State& p = s_[style];
    if (p.strikes == 0) return {Admit::Normal, 0};
    if (nowMs < p.pauseUntil) {
        const auto wait = static_cast<unsigned long long>(p.pauseUntil) - static_cast<unsigned long long>(nowMs);
        return {Admit::Paused, wait > LLONG_MAX ? LLONG_MAX : static_cast<long long>(wait)};
    }
    if (p.probeInFlight) return {Admit::Paused, PROBE_WAIT_MS};
    p.probeInFlight = true;
    return {Admit::Probe, 0};
}
void ServerPause::answered(int style, int status, bool probe, long long retryAfterMs, long long nowMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    State& p = s_[style];
    const bool refused = status == 401 || status == 403 || status == 429 || status >= 500;
    if (probe) p.probeInFlight = false;
    if (!refused) { if (probe) { p.strikes = 0; p.pauseUntil = 0; } return; }
    if (!probe && p.strikes > 0) return;               // requests already in flight do not lengthen a pause
    const double jitter = jitter_();
    if (!std::isfinite(jitter) || jitter < 0 || jitter >= 1) throw std::invalid_argument("invalid pause jitter");
    p.strikes = std::min(10, p.strikes + 1);
    // Java parity: cap BEFORE jitter, so the final randomized delay can exceed MAX_MS.
    long long delay = std::min(MAX_MS, FIRST_MS << std::min(5, p.strikes - 1));
    delay = static_cast<long long>(static_cast<double>(delay) * (0.8 + 0.4 * jitter));
    delay = std::max(delay, retryAfterMs);
    p.pauseUntil = nowMs > LLONG_MAX - delay ? LLONG_MAX : nowMs + delay;
}
void ServerPause::releaseProbe(int style) { std::lock_guard<std::mutex> lock(mutex_); s_[style].probeInFlight = false; }
int ServerPause::strikes(int style) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = s_.find(style);
    return it == s_.end() ? 0 : it->second.strikes;
}

std::string rawCacheName(int style, const std::string& version, int z, int x, int y) {
    return "s" + std::to_string(style) + "_" + version + "_" + std::to_string(z) + "_" + std::to_string(x) + "_" +
           std::to_string(y) + ".vmp4";
}
std::vector<std::string> planCacheTrim(std::vector<CacheFile> files, long long budget,
                                     const std::function<bool(const std::string&)>& erase) {
    if (budget < 0) throw std::invalid_argument("negative cache budget");
    files.erase(std::remove_if(files.begin(), files.end(), [](const CacheFile& f) { return !endsWith(f.name, ".vmp4"); }), files.end());
    long long total = 0;
    for (const auto& f : files) {
        if (f.size < 0) throw std::invalid_argument("negative cache size");
        if (f.size > LLONG_MAX - total) throw std::overflow_error("cache total overflow");
        total += f.size;
    }
    std::vector<std::string> out;
    if (total <= budget) return out;
    std::stable_sort(files.begin(), files.end(), [](const CacheFile& a, const CacheFile& b) { return a.mtime < b.mtime; });
    for (const auto& f : files) {
        if (total <= (budget / 4) * 3 + (budget % 4) * 3 / 4) break;
        out.push_back(f.name);
        if (!erase || erase(f.name)) total -= f.size;
    }
    return out;
}
}  // namespace iosmaps::apple
