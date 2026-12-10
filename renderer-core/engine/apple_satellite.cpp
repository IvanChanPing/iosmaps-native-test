#include "apple_client.hpp"
#include "apple_crypto.hpp"
#include "apple_url.hpp"
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <chrono>
#include <climits>
#include <memory>

namespace iosmaps::apple {
namespace {
constexpr char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
// Purpose: match Kotlin toByteArray(US_ASCII), including one replacement per Unicode scalar.
// Invocation: CDN key/plaintext encoding; token strings originate from UTF-8-validated manifest.
// Contract: ASCII passes through, each non-ASCII scalar becomes '?'. Verification: Java oracle Unicode case.
std::string ascii(const std::string& value) {
    std::string result;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c < 128) result += static_cast<char>(c);
        else {
            result += '?';
            while (i + 1 < value.size() && (static_cast<unsigned char>(value[i + 1]) & 0xc0) == 0x80) ++i;
        }
    }
    return result;
}
std::string percent(const std::string& value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '.' || c == '-' || c == '~') result += static_cast<char>(c);
        else { result += '%'; result += hex[c >> 4]; result += hex[c & 15]; }
    }
    return result;
}
}

// Purpose: exact NativeTileClient.fetchSatellite -> AppleFlyoverSource.Cdn.sign request construction.
// Invocation: deterministic overload for tests; random/time overload for production.
// Contract: Java parameter order, raw path/query, ASCII conversion, +4200 seconds, zero IV,
// AES-256-CBC with EVP default PKCS padding, standard Base64 and percent encoding. No sid is added.
// Every crypto call is checked; exceptions expose no credentials. Requires OpenSSL libcrypto.
// Verification: Java JCE oracle equality for both scales, query/fragment/Unicode and padding boundaries.
TileRequest buildSatelliteRequest(const Manifest& manifest, int scale, int z, int x, int y,
                                  const std::string& nonce, long long nowSeconds) {
    const auto it = manifest.satellite.find(scale);
    if (it == manifest.satellite.end() || it->second.style != 7 || (scale != 1 && scale != 2))
        throw ManifestError("satellite scale unavailable");
    if (nonce.size() != 16 || nonce.find_first_not_of(alphabet) != std::string::npos)
        throw std::invalid_argument("CDN nonce must be 16 alphanumeric characters");
    if (nowSeconds > LLONG_MAX - 4200) throw std::overflow_error("CDN expiry overflow");
    const auto& set = it->second;
    const std::string url = set.url + (set.url.find('?') != std::string::npos ? "&" : "?") +
        "style=7&size=2&scale=" + std::to_string(scale) + "&v=" + set.version + "&z=" + std::to_string(z) +
        "&x=" + std::to_string(x) + "&y=" + std::to_string(y);
    const auto parts = detail::parseAppleUrl(url);
    // java.net.URI rejects spaces, controls and malformed escapes, unlike java.net.URL.
    for (std::size_t i = 0; i < url.size(); ++i) {
        const auto c = static_cast<unsigned char>(url[i]);
        if (c <= 32 || c == 127 || c == '\\' || c == '"' || c == '<' || c == '>' || c == '{' || c == '}' || c == '|' || c == '^' || c == '`')
            throw ManifestError("invalid CDN URI");
        if (c == '%') {
            auto digit = [](char d) { return (d >= '0' && d <= '9') || (d >= 'a' && d <= 'f') || (d >= 'A' && d <= 'F'); };
            if (url.size() - i < 3 || !digit(url[i + 1]) || !digit(url[i + 2])) throw ManifestError("invalid CDN URI escape");
            i += 2;
        }
    }
    return {url + (parts.hasQuery ? "&" : "?") + "accessKey=" +
                detail::cdnAccessKey(manifest.token, parts.path + (parts.hasQuery ? "?" + parts.query : ""), nonce, nowSeconds),
            {}};
}

// Purpose: the shared Apple CDN signature (Flyover Cdn.sign, satellite, asset/v3 TreeAssets.sign).
// Contract: key = SHA-256(ascii(salt + token + nonce)); AES-256-CBC, zero IV, PKCS padding over
// ascii(signedText + expiry + nonce); returns percent-encoded "expiry_nonce_base64". Validates nonce/expiry.
std::string detail::cdnAccessKey(const std::string& token, const std::string& signedText, const std::string& nonce,
                                 long long nowSeconds) {
    if (nonce.size() != 16 || nonce.find_first_not_of(alphabet) != std::string::npos)
        throw std::invalid_argument("CDN nonce must be 16 alphanumeric characters");
    if (nowSeconds > LLONG_MAX - 4200) throw std::overflow_error("CDN expiry overflow");
    const auto expiry = std::to_string(nowSeconds + 4200);
    const auto keyText = ascii("4cjLaD4jGRwlQ9U" + token + nonce);
    const auto key = crypto::sha256(reinterpret_cast<const std::uint8_t*>(keyText.data()), keyText.size());
    const auto plain = ascii(signedText + expiry + nonce);
    if (plain.size() > INT_MAX - 16) throw std::length_error("CDN plaintext too large");
    std::vector<std::uint8_t> encrypted(plain.size() + 16);
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    const unsigned char iv[16] = {};
    int written = 0, tail = 0;
    if (!context || EVP_EncryptInit_ex(context.get(), EVP_aes_256_cbc(), nullptr, key.data(), iv) != 1 ||
        EVP_EncryptUpdate(context.get(), encrypted.data(), &written,
                          reinterpret_cast<const unsigned char*>(plain.data()), static_cast<int>(plain.size())) != 1 ||
        EVP_EncryptFinal_ex(context.get(), encrypted.data() + written, &tail) != 1)
        throw std::runtime_error("CDN encryption failed");
    encrypted.resize(static_cast<std::size_t>(written) + tail);
    return percent(expiry + "_" + nonce + "_" + crypto::base64(encrypted.data(), encrypted.size()));
}

std::string detail::randomCdnNonce() {
    std::string nonce;
    while (nonce.size() < 16) {
        unsigned char value;
        if (RAND_bytes(&value, 1) != 1) throw std::runtime_error("CDN randomness unavailable");
        // Rejection sampling matches SecureRandom.nextInt(62)'s uniform alphabet selection.
        if (value < 248) nonce += alphabet[value % 62];
    }
    return nonce;
}

TileRequest buildSatelliteRequest(const Manifest& manifest, int scale, int z, int x, int y) {
    const auto nonce = detail::randomCdnNonce();
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return buildSatelliteRequest(manifest, scale, z, x, y, nonce, now);
}
}
