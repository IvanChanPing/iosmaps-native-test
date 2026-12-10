// apple_crypto.cpp — see apple_crypto.hpp. Cryptographic primitives delegate to libcrypto.
#include "apple_crypto.hpp"
#include <openssl/sha.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <climits>
#include <stdexcept>

namespace iosmaps::crypto {
namespace {
// Purpose: preserve the prior hash input domain without copying or padding messages.
// Invocation: both hashes before entering libcrypto.
// Contract: reject impossible lengths and null nonempty buffers before any library read.
// Verification: huge declared sizes and null-input regressions in the host suite.
void validateHash(const std::uint8_t* data, std::size_t size, std::size_t block, std::size_t lenBytes) {
    const auto limit = std::vector<std::uint8_t>().max_size();
    if (size > limit - block - lenBytes || (lenBytes == 8 && size > UINT64_MAX / 8))
        throw std::length_error("hash input too large");
    if (!data && size) throw std::invalid_argument("null hash input");
}
}  // namespace

std::array<std::uint8_t, 16> detail::sha512Length(std::uint64_t bytes) {
    std::array<std::uint8_t, 16> result{};
    const std::uint64_t high = bytes >> 61, low = bytes << 3;
    for (int i = 0; i < 8; ++i) {
        result[i] = static_cast<std::uint8_t>(high >> (56 - i * 8));
        result[i + 8] = static_cast<std::uint8_t>(low >> (56 - i * 8));
    }
    return result;
}

// Purpose: replace our SHA-256 compression and padding with the library implementation.
// Invocation: satellite signing and host tests via the unchanged public API.
// Contract: checked readable input, caller-owned digest; value-free library failure exception.
// Verification: FIPS 180-4 vectors and fixed Python block-boundary expectations.
std::array<std::uint8_t, 32> sha256(const std::uint8_t* data, std::size_t size) {
    validateHash(data, size, 64, 8);
    std::array<std::uint8_t, 32> out{};
    if (!SHA256(data, size, out.data())) throw std::runtime_error("SHA256 failed");
    return out;
}

// Purpose: delegate SHA-512, including message padding and compression, to libcrypto.
// Invocation: tile authorization and host tests via the unchanged public API.
// Contract: checked readable input, caller-owned digest; no shared static output storage.
// Verification: FIPS 180-4 vectors and fixed Python padding/block-boundary expectations.
std::array<std::uint8_t, 64> sha512(const std::uint8_t* data, std::size_t size) {
    validateHash(data, size, 128, 16);
    std::array<std::uint8_t, 64> out{};
    if (!SHA512(data, size, out.data())) throw std::runtime_error("SHA512 failed");
    return out;
}

// Purpose: use one-shot library HMAC without deprecated context APIs.
// Invocation: tile authorization and host tests; EVP_sha256 selects the required digest.
// Contract: explicit empty key, int-sized key checked before narrowing, prior message-size guard;
// caller-owned digest; library failures throw without credentials and no state is shared.
// Verification: RFC 4231, fixed Python empty/long-key/boundary vectors and null/oversize tests.
std::array<std::uint8_t, 32> hmacSha256(const std::uint8_t* key, std::size_t keySize, const std::uint8_t* msg, std::size_t msgSize) {
    if (msgSize > std::vector<std::uint8_t>().max_size() - 64 - 72) throw std::length_error("HMAC message too large");
    if (keySize > INT_MAX) throw std::length_error("HMAC key too large");
    if ((!key && keySize) || (!msg && msgSize)) throw std::invalid_argument("null HMAC input");
    const std::uint8_t empty = 0;
    std::array<std::uint8_t, 32> out{};
    unsigned int length = 0;
    if (!HMAC(EVP_sha256(), keySize ? key : &empty, static_cast<int>(keySize),
              msgSize ? msg : &empty, msgSize, out.data(), &length) || length != out.size())
        throw std::runtime_error("HMAC-SHA256 failed");
    return out;
}

// Purpose: one-shot library Base64 without the deprecated BIO/decrepit dependency.
// Invocation: tile authorization and satellite signing via the unchanged public wrapper.
// Contract: padded RFC 4648, no newlines; input/output fit int before narrowing;
// local output includes trailing-NUL space. Allocation/library failures propagate; no external IO.
// Verification: RFC 4648 and fixed Python binary/boundary vectors, null and size-limit regressions.
std::string base64(const std::uint8_t* data, std::size_t size) {
    std::string out;
    const auto groups = size / 3 + (size % 3 != 0);
    if (size > INT_MAX || groups > (out.max_size() - 1) / 4 || groups > INT_MAX / 4)
        throw std::length_error("Base64 input too large");
    if (!data && size) throw std::invalid_argument("null Base64 input");
    if (!size) return out;
    const auto encodedSize = groups * 4;
    out.resize(encodedSize + 1);
    const auto written = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), data, static_cast<int>(size));
    if (static_cast<std::size_t>(written) != encodedSize) throw std::runtime_error("Base64 encoding failed");
    out.resize(encodedSize);
    return out;
}
}  // namespace iosmaps::crypto
