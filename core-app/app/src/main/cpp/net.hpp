#pragma once
// net — HTTPS for iOS Maps Core (2026-12-10) on libcurl + BoringSSL. Trust = the Mozilla CA bundle shipped as the app asset
// cacert.pem (curl.se/docs/caextract.html, MPL 2.0) passed with CURLOPT_CAINFO_BLOB; peer and host are always verified.
// One curl handle per calling thread is kept, so connections are reused (keep-alive) by each worker.
// HTTPS only, redirects are not followed (a 3xx comes back as the status; custom auth headers never leave the origin).
// Limits: 15 s connect, 30 s total, 32 MiB body. No HTTP/2 yet (nghttp2 not built), no content-encoding (identity bodies).
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace iosmaps::core::net {
using Headers = std::vector<std::pair<std::string, std::string>>;
struct Response {
    long status = 0;                 // HTTP status; 0 = transport failure (see error)
    std::vector<std::uint8_t> body;
    std::string error;
    double seconds = 0;              // CURLINFO_TOTAL_TIME
};
bool init(std::string caBundlePem);  // once, before any request (curl_global_init + CA bundle); false = curl unusable
std::size_t caBytes();
Response get(const std::string& url, const Headers& headers);
Response post(const std::string& url, const std::string& body, const Headers& headers);
}
