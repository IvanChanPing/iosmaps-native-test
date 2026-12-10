#pragma once
// apple_asset — Apple 3D asset requests: tree/landmark models (DVas, style 59) and materials (DvMt, style 60)
// (new engine, Claude 2026-12-10). Built from engine-keep/KNOWLEDGE.md s5; reproduces TreeAssets.fetch/sign output.
// APPLE: GET https://gspe19-ssl.ls.apple.com/asset/v3/{model|material}/{u64}/{tileset version}?style={59|60}&preflight=2
//   &sid=<40 digits>&accessKey=<CDN signature over path?query&sid=SID>; body may be gzip.
// OURS: disk name {kind}_{hex id}_{version}.bin, 16 MiB inflate cap, 30 s retry after a failure.
// Signature: shared with satellite tiles (detail::cdnAccessKey in apple_satellite.cpp). HTTP is not here (ticket 09).
// Library: zlib (NDK stable API) for gzip, OpenSSL/BoringSSL for crypto and randomness.
// Verification: new/test_asset.cpp (Java sign() oracle, live Apple fetch compared with stored assets).
#include <cstdint>
#include <string>
#include <vector>

namespace iosmaps::apple {
enum class AssetKind { Model, Material };   // DVas style 59, DvMt style 60
constexpr long long ASSET_RETRY_NS = 30'000'000'000LL;     // OURS
constexpr std::size_t ASSET_MAX_BYTES = 16u << 20;         // OURS inflate cap

std::string assetUrl(AssetKind kind, std::uint64_t id, const std::string& version);        // unsigned
std::string assetCacheName(AssetKind kind, std::uint64_t id, const std::string& version);
// Deterministic signer for tests: sid = 40 digits, nonce = 16 [A-Za-z0-9], nowSeconds = wall clock seconds.
std::string signAssetUrl(const std::string& url, const std::string& token, const std::string& sid,
                         const std::string& nonce, long long nowSeconds);
// Production signer: one random 40-digit sid per instance (Java: per process), fresh nonce and time per request.
class AssetSigner {
public:
    AssetSigner();
    std::string sign(const std::string& url, const std::string& token) const;
    const std::string& sid() const { return sid_; }
private:
    std::string sid_;
};
// Response body -> asset bytes: gzip (1f 8b, body longer than 2 bytes) is inflated, members concatenated, capped at
// ASSET_MAX_BYTES; anything else is returned as is. Throws std::runtime_error on a corrupt or oversized gzip body.
std::vector<std::uint8_t> unwrapAssetBody(const std::uint8_t* data, std::size_t size);
}  // namespace iosmaps::apple
