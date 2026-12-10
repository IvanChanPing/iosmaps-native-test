#pragma once
// apple_crypto — the hash/MAC/encoding primitives Apple's map servers need (new engine, Claude 2026-12-10).
// Implementation: bundled BoringSSL on the app, installed OpenSSL on the server; no private crypto algorithms.
// Used by apple_client (tile auth = Base64(HMAC-SHA256(SHA-512(salt+token), version)), KNOWLEDGE.md s1).
// Test executable asserts published vectors and fixed Python-generated binary boundary expectations.
// One-shot APIs read input synchronously: allocation failures propagate; null nonempty buffers/oversizes throw before reads.
// HMAC keys must fit int; Base64 encoded output must fit int. Library failures throw value-free runtime errors.
// Caller supplies a readable buffer for every nonzero size; no streaming interface is provided.
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace iosmaps::crypto {
namespace detail {
// Purpose: encode SHA-512's 128-bit bit count without allocating a huge message.
// Invocation: retained compatibility helper and synthetic regression only; libcrypto owns actual SHA padding.
// Contract: byte count is uint64; this helper does not participate in digest calculation.
// Verification: 2^61 and UINT64_MAX length byte assertions.
std::array<std::uint8_t, 16> sha512Length(std::uint64_t bytes);
}
std::array<std::uint8_t, 32> sha256(const std::uint8_t* data, std::size_t size);
std::array<std::uint8_t, 64> sha512(const std::uint8_t* data, std::size_t size);
std::array<std::uint8_t, 32> hmacSha256(const std::uint8_t* key, std::size_t keySize, const std::uint8_t* msg, std::size_t msgSize);
std::string base64(const std::uint8_t* data, std::size_t size);
}  // namespace iosmaps::crypto
