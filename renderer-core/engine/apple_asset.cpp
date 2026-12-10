// apple_asset.cpp — see apple_asset.hpp.
#include "apple_asset.hpp"
#include "apple_url.hpp"
#include <openssl/rand.h>
#include <zlib.h>
#include <chrono>
#include <cstdio>
#include <stdexcept>

namespace iosmaps::apple {
namespace {
const char* kindName(AssetKind k) { return k == AssetKind::Model ? "model" : "material"; }
int kindStyle(AssetKind k) { return k == AssetKind::Model ? 59 : 60; }
}

// TreeAssets.fetch: HOST + kind + "/" + Long.toUnsignedString(id) + "/" + version + "?style=" + style + "&preflight=2"
std::string assetUrl(AssetKind kind, std::uint64_t id, const std::string& version) {
    return std::string("https://gspe19-ssl.ls.apple.com/asset/v3/") + kindName(kind) + "/" + std::to_string(id) + "/" +
           version + "?style=" + std::to_string(kindStyle(kind)) + "&preflight=2";
}
// TreeAssets.fetch disk file: kind + "_" + Long.toHexString(id) + "_" + version + ".bin"
std::string assetCacheName(AssetKind kind, std::uint64_t id, const std::string& version) {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%llx", static_cast<unsigned long long>(id));
    return std::string(kindName(kind)) + "_" + hex + "_" + version + ".bin";
}

// TreeAssets.sign: signed text = path + "?" + query + "&sid=" + sid; URL gains "&sid=" + sid + "&accessKey=" + key.
// DELIBERATE difference: Java sign() signs any URL; this accepts only what parseAppleUrl accepts (https Apple
// hosts) and requires the style/preflight query assetUrl always writes, so a token-derived key never goes elsewhere.
std::string signAssetUrl(const std::string& url, const std::string& token, const std::string& sid,
                         const std::string& nonce, long long nowSeconds) {
    if (sid.size() != 40 || sid.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("asset sid must be 40 digits");
    const auto parts = detail::parseAppleUrl(url);
    if (!parts.hasQuery) throw std::invalid_argument("asset URL needs its style/preflight query");
    const std::string signedText = parts.path + "?" + parts.query + "&sid=" + sid;
    return url + "&sid=" + sid + "&accessKey=" + detail::cdnAccessKey(token, signedText, nonce, nowSeconds);
}

AssetSigner::AssetSigner() {
    while (sid_.size() < 40) {
        unsigned char value;
        if (RAND_bytes(&value, 1) != 1) throw std::runtime_error("asset sid randomness unavailable");
        if (value < 250) sid_ += static_cast<char>('0' + value % 10);   // uniform digits (Java nextInt(10))
    }
}
std::string AssetSigner::sign(const std::string& url, const std::string& token) const {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return signAssetUrl(url, token, sid_, detail::randomCdnNonce(), now);
}

// TreeAssets.fetch gzip branch (GZIPInputStream reads concatenated members; 16 MiB cap).
// After the first member, bytes that do not form a complete valid gzip header end the body (Java GZIPInputStream
// readTrailer catches the header exception and reports end of stream; GNU gzip: "trailing garbage ignored").
// Once a later member's header is complete (gz_header.done == 1, zlib.h inflateGetHeader), damage throws, as in Java.
// DELIBERATE difference: reserved FLG bits throw (zlib; RFC 1952 2.3.1.2 "must give an error indication"), Java
// ignores them. Apple never sets them; a set bit may announce a field that changes how later bytes are read.
std::vector<std::uint8_t> unwrapAssetBody(const std::uint8_t* data, std::size_t size) {
    if (!(size > 2 && data[0] == 0x1f && data[1] == 0x8b)) return std::vector<std::uint8_t>(data, data + size);
    std::vector<std::uint8_t> out;
    z_stream z{};
    if (inflateInit2(&z, 16 + MAX_WBITS) != Z_OK) throw std::runtime_error("gzip init failed");
    z.next_in = const_cast<Bytef*>(data);
    z.avail_in = static_cast<uInt>(size);   // asset bodies are far below 4 GiB; checked below
    if (size > 0xffffffffu) { inflateEnd(&z); throw std::runtime_error("Asset body too large"); }
    unsigned char buffer[8192];
    gz_header head{};
    bool laterMember = false;
    for (;;) {
        z.next_out = buffer; z.avail_out = sizeof buffer;
        const int rc = inflate(&z, Z_NO_FLUSH);
        const std::size_t got = sizeof buffer - z.avail_out;
        if (out.size() + got > ASSET_MAX_BYTES) { inflateEnd(&z); throw std::runtime_error("Asset too large"); }
        out.insert(out.end(), buffer, buffer + got);
        if (rc == Z_STREAM_END) {
            // Another member follows only if the next bytes are a gzip header; otherwise stop (single member normal).
            if (z.avail_in > 2 && z.next_in[0] == 0x1f && z.next_in[1] == 0x8b) {
                // A complete deflate member header with reserved FLG bits is an error here too, not trailing data
                // (zlib would stop with done == 0 and the member would be dropped silently; Astra W1 finding 1).
                if (z.avail_in >= 4 && z.next_in[2] == 8 && (z.next_in[3] & 0xe0) != 0) {
                    inflateEnd(&z); throw std::runtime_error("gzip reserved header flags");
                }
                head = gz_header{};
                if (inflateReset(&z) != Z_OK || inflateGetHeader(&z, &head) != Z_OK) {
                    inflateEnd(&z); throw std::runtime_error("gzip reset failed");
                }
                laterMember = true;
                continue;
            }
            break;
        }
        const bool stalled = z.avail_in == 0 && got == 0;
        if (rc != Z_OK || stalled) {
            if (laterMember && head.done == 0) break;   // incomplete/invalid next header: end of body, like Java
            inflateEnd(&z);
            throw std::runtime_error(rc != Z_OK ? "Corrupt gzip asset body" : "Truncated gzip asset body");
        }
    }
    inflateEnd(&z);
    return out;
}
}  // namespace iosmaps::apple
