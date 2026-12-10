#include "apple_url.hpp"
#include "apple_client.hpp"
#include <algorithm>
#include <climits>

namespace iosmaps::apple::detail {
AppleUrl parseAppleUrl(const std::string& input) {
    AppleUrl result;
    const auto first = input.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string::npos) throw ManifestError("empty tileset URL");
    const auto last = input.find_last_not_of(" \t\r\n\f\v");
    result.text = input.substr(first, last - first + 1);
    if (result.text.size() >= 4) {
        std::string prefix = result.text.substr(0, 4);
        for (char& c : prefix) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (prefix == "url:") result.text.erase(0, 4);
    }
    const auto colon = result.text.find(':');
    std::string scheme = result.text.substr(0, colon);
    for (char& c : scheme) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (scheme != "https" || colon == std::string::npos || result.text.compare(colon, 3, "://") != 0)
        throw ManifestError("unsupported tileset scheme");
    result.text.replace(0, colon, scheme);
    const auto from = colon + 3;
    auto end = result.text.find_first_of("/?#", from);
    if (end == std::string::npos) end = result.text.size();
    std::string host = result.text.substr(from, end - from);
    const auto at = host.find('@');
    if (at != std::string::npos) {
        if (host.find('@', at + 1) != std::string::npos) throw ManifestError("multiple URL userinfo components");
        host.erase(0, at + 1);
    }
    const auto portAt = host.find(':');
    if (portAt != std::string::npos) {
        const std::string port = host.substr(portAt + 1);
        if (!port.empty()) {
            std::size_t i = 0;
            const bool negative = port[0] == '-';
            if (negative || port[0] == '+') ++i;
            if (i == port.size()) throw ManifestError("invalid tileset port");
            unsigned long long value = 0;
            for (; i < port.size(); ++i) {
                if (port[i] < '0' || port[i] > '9') throw ManifestError("invalid tileset port");
                value = value * 10 + static_cast<unsigned>(port[i] - '0');
                if (value > INT_MAX) throw ManifestError("tileset port overflow");
            }
            if (negative && value > 1) throw ManifestError("invalid tileset port");
        }
        host.resize(portAt);
    }
    const std::string suffix = ".ls.apple.com";
    if (host.size() < suffix.size() || host.compare(host.size() - suffix.size(), suffix.size(), suffix) != 0)
        throw ManifestError("unsupported tileset host");
    const auto fragment = result.text.find('#');
    const auto query = result.text.find('?');
    const auto limit = fragment == std::string::npos ? result.text.size() : fragment;
    result.hasQuery = query != std::string::npos && query < limit;
    if (result.hasQuery) {
        result.queryAt = query;
        result.query = result.text.substr(query + 1, limit - query - 1);
    }
    result.path = result.text.substr(end, (result.hasQuery ? query : limit) - end);
    return result;
}
}
