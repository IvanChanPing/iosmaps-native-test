// net.cpp — see net.hpp.
#include "net.hpp"
#include <curl/curl.h>
#include <memory>

namespace iosmaps::core::net {
namespace {
constexpr std::size_t MAX_BODY = 32u * 1024u * 1024u;
std::string ca;   // must outlive every request (CURL_BLOB_NOCOPY)

struct Handle {
    CURL* curl = curl_easy_init();
    ~Handle() { if (curl) curl_easy_cleanup(curl); }
    // A new easy handle starts with an empty DNS cache. curl keeps a failed name lookup for half of
    // CURLOPT_DNS_CACHE_TIMEOUT (default 60 s), since 8.22 only when the resolver answered "name does not exist"
    // (curl.se/libcurl/c/CURLOPT_DNS_CACHE_TIMEOUT.html). After a resolve or connect failure the next request therefore
    // starts clean. Not proven to be the cause in CI run 48576626394 (retries 2 and 3 failed in 0 ms); a safeguard.
    void renew() { if (curl) curl_easy_cleanup(curl); curl = curl_easy_init(); }
};
Handle& threadHandle() {
    thread_local Handle handle;
    return handle;
}
std::size_t append(char* data, std::size_t size, std::size_t count, void* user) {
    auto* body = static_cast<std::vector<std::uint8_t>*>(user);
    const std::size_t n = size * count;
    if (body->size() + n > MAX_BODY) return 0;   // aborts the transfer (CURLE_WRITE_ERROR)
    body->insert(body->end(), data, data + n);
    return n;
}
Response perform(const std::string& url, const Headers& headers, const std::string* postBody) {
    Response r;
    Handle& handle = threadHandle();
    if (!handle.curl) handle.renew();   // an earlier renew() may have failed to allocate
    CURL* curl = handle.curl;
    if (!curl) { r.error = "curl_easy_init failed"; return r; }
    curl_easy_reset(curl);   // keeps the connection cache
    char error[CURL_ERROR_SIZE] = {0};
    curl_slist* list = nullptr;
    for (const auto& [name, value] : headers) {
        curl_slist* next = curl_slist_append(list, (name + ": " + value).c_str());
        if (!next) { curl_slist_free_all(list); r.error = "curl_slist_append failed"; return r; }
        list = next;
    }
    curl_blob blob{const_cast<char*>(ca.data()), ca.size(), CURL_BLOB_NOCOPY};
    // Every option result is checked: if this curl build rejects one, the request is refused, never sent weaker.
    // HTTPS only, and NO redirects: custom headers (Maps-Auth-Token) would otherwise travel to the redirect target
    // (curl.se/libcurl/c/CURLOPT_HTTPHEADER.html); a 3xx is returned to the caller and logged instead.
    std::vector<CURLcode> options = {
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str()),
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https"),
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L),
        curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob),
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list),
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L),
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L),
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L),            // required with threads
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L),
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L),
        curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error),
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append),
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &r.body),
        // Advertise and decode gzip/deflate (iOS asks for compressed bodies too). Without this curl ignores a
        // Content-Encoding the server applies unasked and hands back compressed bytes. MAX_BODY counts decoded bytes.
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, ""),
    };
    if (postBody) {
        options.push_back(curl_easy_setopt(curl, CURLOPT_POSTFIELDS, postBody->data()));
        options.push_back(curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(postBody->size())));
    }
    for (CURLcode c : options) {
        if (c != CURLE_OK) {
            curl_slist_free_all(list);
            r.error = std::string("curl option refused: ") + curl_easy_strerror(c);
            return r;
        }
    }
    const CURLcode code = curl_easy_perform(curl);
    curl_slist_free_all(list);
    curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &r.seconds);
    if (code != CURLE_OK) {
        r.error = std::string(curl_easy_strerror(code)) + (error[0] ? std::string(": ") + error : std::string());
        r.status = 0;
        r.retryable = code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT || code == CURLE_OPERATION_TIMEDOUT ||
                      code == CURLE_SEND_ERROR || code == CURLE_RECV_ERROR || code == CURLE_GOT_NOTHING || code == CURLE_PARTIAL_FILE;
        if (code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT) handle.renew();
        return r;
    }
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &r.status);
    return r;
}
}  // namespace

bool init(std::string caBundlePem) {
    ca = std::move(caBundlePem);
    return curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
}
std::size_t caBytes() { return ca.size(); }
Response get(const std::string& url, const Headers& headers) { return perform(url, headers, nullptr); }
Response post(const std::string& url, const std::string& body, const Headers& headers) { return perform(url, headers, &body); }
}  // namespace iosmaps::core::net
