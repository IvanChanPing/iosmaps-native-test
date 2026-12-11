#pragma once
// net — HTTPS for iOS Maps Core (2026-12-10) on libcurl + BoringSSL. Trust = the Mozilla CA bundle shipped as the app asset
// cacert.pem (curl.se/docs/caextract.html, MPL 2.0) passed with CURLOPT_CAINFO_BLOB; peer and host are always verified.
// One curl handle per calling thread is kept, so connections are reused (keep-alive) by each worker.
// HTTPS only, redirects are not followed (a 3xx comes back as the status; custom auth headers never leave the origin).
// Limits: 15 s connect, 30 s total, 32 MiB decoded body. No HTTP/2 yet (nghttp2 not built). gzip/deflate bodies are decoded
// (Apple's edge can send gzip even unasked, CI run 48589646118).
#include <cstdint>
#include <functional>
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
    // status 0 only: the failure is one a later attempt can fix (curl codes 6 resolve, 7 connect, 28 timeout, 55 send,
    // 56 receive, 52 empty reply, 18 short reply; curl.se/libcurl/c/libcurl-errors.html). Certificate/TLS, URL, option and
    // allocation failures stay false: retrying them would hide a real fault.
    bool retryable = false;
    bool cancelled = false;          // obsolete demand, not a failed tile; incomplete body must not enter the cache
};
bool init(std::string caBundlePem);  // once, before any request (curl_global_init + CA bundle); false = curl unusable
std::size_t caBytes();
// Purpose: stop obsolete tile work without occupying a worker until its network timeout.
// Invocation: core tile worker supplies a thread-safe demand predicate; manifest and logs omit it.
// Contract: libcurl multi on the calling thread, 100 ms poll ceiling, checked completion and handle detachment;
// the persistent handle retains connections. Verification: CI builds and drives real fast pan/pinch requests.
Response get(const std::string& url, const Headers& headers, const std::function<bool()>& cancel = {});
Response post(const std::string& url, const std::string& body, const Headers& headers);
}
