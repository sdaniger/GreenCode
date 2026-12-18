#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace greencode::crypto {

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data);
std::array<uint8_t, 32> sha256(std::string_view text);
std::string sha256_hex(std::string_view text);

std::string hex_encode(std::span<const uint8_t> data);
std::optional<std::vector<uint8_t>> hex_decode(std::string_view hex);

std::string base64_encode(std::span<const uint8_t> data);
std::optional<std::vector<uint8_t>> base64_decode(std::string_view b64);
std::string base64url_encode(std::span<const uint8_t> data);

std::vector<uint8_t> random_bytes(size_t count);
std::string random_hex(size_t byte_count);
std::string generate_uuid_v4();

// AES-256-GCM authenticated encryption (nonce || ciphertext || tag)
std::optional<std::vector<uint8_t>> aes256_gcm_encrypt(
    std::span<const uint8_t> key32,
    std::span<const uint8_t> plaintext,
    std::span<const uint8_t> aad = {});

std::optional<std::vector<uint8_t>> aes256_gcm_decrypt(
    std::span<const uint8_t> key32,
    std::span<const uint8_t> sealed,
    std::span<const uint8_t> aad = {});

}  // namespace greencode::crypto
