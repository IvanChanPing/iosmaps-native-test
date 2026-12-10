// apple_tiles.cpp — see apple_tiles.hpp. Hashing, HMAC and Base64 come from BoringSSL (bundled with the app).
#include "apple_tiles.hpp"
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <vector>

namespace iosmaps::core::apple {
namespace {
// Protobuf wire reading, limited to what the manifest needs. Unknown fields of any wire type are stepped over;
// groups (wire 3/4, unused by the manifest today) are skipped with a nesting limit.
struct Field {
    std::uint32_t number = 0;
    unsigned wire = 0;
    std::uint64_t value = 0;                 // wire 0
    const std::uint8_t* data = nullptr;      // wire 2
    std::size_t size = 0;
};

class Message {
public:
    Message(const std::uint8_t* data, std::size_t size) : at_(data), end_(data + size) {}
    explicit Message(const Field& f) : Message(f.data, f.size) {}

    // Reads the next field; false at the end of the message.
    bool next(Field& f) {
        while (at_ != end_) {
            const std::uint64_t key = varint();
            if (key > 0xFFFFFFFFu || (key >> 3) == 0) throw ServiceError("manifest: bad field key");
            f = Field{};
            f.number = static_cast<std::uint32_t>(key >> 3);
            f.wire = static_cast<unsigned>(key & 7);
            switch (f.wire) {
                case 0: f.value = varint(); return true;
                case 1: skip(8); continue;
                case 2: {
                    const std::uint64_t length = varint();
                    if (length > static_cast<std::uint64_t>(end_ - at_)) throw ServiceError("manifest: field runs past its message");
                    f.data = at_;
                    f.size = static_cast<std::size_t>(length);
                    at_ += f.size;
                    return true;
                }
                case 3: skipGroup(f.number, 1); continue;
                case 5: skip(4); continue;
                default: throw ServiceError("manifest: bad wire type");
            }
        }
        return false;
    }

private:
    std::uint64_t varint() {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            if (at_ == end_) throw ServiceError("manifest: varint cut short");
            const std::uint8_t byte = *at_++;
            if (shift == 63 && byte > 1) throw ServiceError("manifest: varint too large");
            value |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
            if (byte < 0x80) return value;
        }
        throw ServiceError("manifest: varint too long");
    }
    void skip(std::size_t n) {
        if (n > static_cast<std::size_t>(end_ - at_)) throw ServiceError("manifest: fixed field cut short");
        at_ += n;
    }
    void skipGroup(std::uint32_t number, int depth) {
        if (depth > 64) throw ServiceError("manifest: groups nested too deep");
        for (;;) {
            if (at_ == end_) throw ServiceError("manifest: group not closed");
            const std::uint64_t key = varint();
            const unsigned wire = static_cast<unsigned>(key & 7);
            const std::uint64_t inner = key >> 3;
            if (wire == 4) {
                if (inner != number) throw ServiceError("manifest: group closed by another number");
                return;
            }
            if (wire == 0) varint();
            else if (wire == 1) skip(8);
            else if (wire == 2) { const std::uint64_t n = varint(); if (n > static_cast<std::uint64_t>(end_ - at_)) throw ServiceError("manifest: field runs past its message"); at_ += n; }
            else if (wire == 3) skipGroup(static_cast<std::uint32_t>(inner), depth + 1);
            else if (wire == 5) skip(4);
            else throw ServiceError("manifest: bad wire type");
        }
    }

    const std::uint8_t* at_;
    const std::uint8_t* end_;
};

// Splits a tileset URL into the request endpoint and the query that moves into Maps-Tile-Style. Accepts only
// https://<host ending in .ls.apple.com>/..., printable ASCII without spaces (the URL and query end up in HTTP headers),
// and no userinfo or port in the authority.
void splitTilesetUrl(const std::string& url, Tileset& out) {
    for (const char c : url)
        if (c < 0x21 || c > 0x7E) throw ServiceError("tileset URL has a character outside printable ASCII");
    std::string scheme = url.substr(0, 8);
    for (char& c : scheme) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (scheme != "https://") throw ServiceError("tileset URL is not https");
    const std::size_t hostEnd = url.find_first_of("/?#", 8);
    const std::string host = url.substr(8, hostEnd == std::string::npos ? std::string::npos : hostEnd - 8);
    static const std::string suffix = ".ls.apple.com";
    if (host.find_first_of("@:") != std::string::npos || host.size() <= suffix.size() ||
        host.compare(host.size() - suffix.size(), suffix.size(), suffix) != 0)
        throw ServiceError("tileset host is not an Apple map server");
    const std::size_t fragment = url.find('#');
    const std::string withoutFragment = url.substr(0, fragment);
    const std::size_t question = withoutFragment.find('?');
    out.endpoint = withoutFragment.substr(0, question);
    out.query = question == std::string::npos ? std::string() : withoutFragment.substr(question + 1);
}

// Base64(HMAC-SHA256(key = SHA-512("4cjLaD4jGRwlQ9U" + token), message = version)).
std::string tileAuth(const std::string& token, const std::string& version) {
    const std::string salted = "4cjLaD4jGRwlQ9U" + token;
    std::uint8_t key[SHA512_DIGEST_LENGTH];
    SHA512(reinterpret_cast<const std::uint8_t*>(salted.data()), salted.size(), key);
    std::uint8_t mac[EVP_MAX_MD_SIZE];
    unsigned int macBytes = 0;
    if (HMAC(EVP_sha256(), key, sizeof key, reinterpret_cast<const std::uint8_t*>(version.data()), version.size(), mac,
             &macBytes) == nullptr || macBytes != 32)
        throw ServiceError("tile auth: HMAC-SHA256 failed");
    std::string text(4 * ((macBytes + 2) / 3) + 1, '\0');   // EVP_EncodeBlock writes a trailing NUL
    const auto written = EVP_EncodeBlock(reinterpret_cast<std::uint8_t*>(&text[0]), mac, macBytes);
    text.resize(static_cast<std::size_t>(written));
    return text;
}

// Zoom levels of the first version record: union of its coverage regions (field 2: 5 = min zoom, 6 = max zoom).
std::uint32_t coveredZooms(const Field& versionRecord, std::uint64_t& id, bool& haveId) {
    std::uint32_t zooms = 0;
    Message version(versionRecord);
    Field f;
    while (version.next(f)) {
        if (f.number == 1 && f.wire == 0) { id = f.value; haveId = true; }
        if (f.number != 2 || f.wire != 2) continue;
        Message region(f);
        Field r;
        bool haveMin = false, haveMax = false;
        std::uint64_t minZoom = 0, maxZoom = 0;
        while (region.next(r)) {
            if (r.wire != 0) continue;
            if (r.number == 5) { minZoom = r.value; haveMin = true; }
            if (r.number == 6) { maxZoom = r.value; haveMax = true; }
        }
        if (haveMin && haveMax && minZoom <= maxZoom && maxZoom <= 30)
            for (std::uint64_t z = minZoom; z <= maxZoom; ++z) zooms |= 1u << z;
    }
    return zooms;
}
}  // namespace

Manifest readManifest(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr && size != 0) throw ServiceError("manifest: no data");
    std::string token;
    std::vector<Field> records;
    Message top(data, size);
    Field f;
    while (top.next(f)) {
        if (f.wire != 2) continue;
        if (f.number == 30) token.assign(reinterpret_cast<const char*>(f.data), f.size);
        else if (f.number == 2) records.push_back(f);
    }
    if (token.empty()) throw ServiceError("manifest: no access token");

    for (const Field& record : records) {
        std::string url;
        bool haveUrl = false, haveVersion = false;
        std::uint64_t style = ~0ull, scale = ~0ull, tileSize = ~0ull, requestStyle = ~0ull;
        Field firstVersion;
        Message fields(record);
        Field r;
        while (fields.next(r)) {
            if (r.number == 1 && r.wire == 2) { url.assign(reinterpret_cast<const char*>(r.data), r.size); haveUrl = true; }
            else if (r.number == 5 && r.wire == 2 && !haveVersion) { firstVersion = r; haveVersion = true; }
            else if (r.wire == 0) {
                if (r.number == 3) style = r.value;
                else if (r.number == 6) scale = r.value;
                else if (r.number == 7) tileSize = r.value;
                else if (r.number == 16) requestStyle = r.value;
            }
        }
        if (style != 1 || requestStyle != 1 || scale != 0 || tileSize != 2) continue;
        if (!haveUrl || !haveVersion) throw ServiceError("manifest: first base tileset record has no URL or version");

        // The first matching record is the base tileset; a broken one is an error, never skipped for the next.
        Manifest m;
        m.tokenBytes = token.size();
        Tileset& base = m.base;
        base.style = 1;
        splitTilesetUrl(url, base);
        std::uint64_t id = 0;
        bool haveId = false;
        base.zooms = coveredZooms(firstVersion, id, haveId);
        if (!haveId || id > 0xFFFFFFFFu) throw ServiceError("manifest: base tileset has no version id");
        if (base.zooms == 0) throw ServiceError("manifest: base tileset covers no zoom");
        base.version = std::to_string(id);
        base.auth = tileAuth(token, base.version);
        return m;
    }
    throw ServiceError("manifest: no style-1 base tileset");
}

Request tileRequest(const Tileset& set, int z, int x, int y) {
    Request request;
    request.url = set.endpoint;
    const std::string style = (set.query.empty() ? std::string() : set.query + "&") + "style=" + std::to_string(set.style) +
                              "&size=2&scale=0&v=" + set.version;
    request.headers = {{"Maps-Tile-X", std::to_string(x)},
                       {"Maps-Tile-Y", std::to_string(y)},
                       {"Maps-Tile-Z", std::to_string(z)},
                       {"Maps-Tile-Style", style},
                       {"Maps-Auth-Token", set.auth}};
    return request;
}
}  // namespace iosmaps::core::apple
