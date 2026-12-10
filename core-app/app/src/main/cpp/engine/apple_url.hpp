#pragma once
#include <string>

namespace iosmaps::apple::detail {
// Purpose: share endpoint validation and Java URL component boundaries across request builders.
// Invocation: manifest selection, vector builder and CDN signer.
// Contract: HTTPS scheme is case-insensitive; host suffix comparison remains case-sensitive like Java.
// Authority ends before / ? #; one userinfo component and a signed int port >= -1 are accepted.
// Verification: Java URL oracle matrix plus fragment/query regression assertions.
// DELIBERATE differences from java.net.URL/URI (Astra W2 review finding 4; Apple manifests contain none of these):
// only the six ASCII whitespace characters are trimmed (Java trims every char <= U+0020), a "url:" prefix is not
// treated as an opaque URI, and path characters that java.net.URI rejects (e.g. "[") are not rejected here.
struct AppleUrl {
    std::string text, path, query;
    bool hasQuery = false;
    std::size_t queryAt = std::string::npos;
};
AppleUrl parseAppleUrl(const std::string& input);
// Shared Apple CDN signature (apple_satellite.cpp): percent-encoded "expiry_nonce_base64(AES)" over signedText.
std::string cdnAccessKey(const std::string& token, const std::string& signedText, const std::string& nonce,
                         long long nowSeconds);
std::string randomCdnNonce();   // 16 chars [a-zA-Z0-9], OpenSSL/BoringSSL RAND_bytes
}
