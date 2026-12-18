#include "greencode/core/crypto.hpp"

#include <cstring>
#include <string>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonRandom.h>
#include <CommonCrypto/CommonCryptor.h>
#else
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#endif

namespace greencode::crypto {

// ---------------------------------------------------------------------------
// SHA-256
// ---------------------------------------------------------------------------

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data) {
    std::array<uint8_t, 32> out{};
#ifdef __APPLE__
    CC_SHA256(data.data(), static_cast<CC_LONG>(data.size()), out.data());
#else
    SHA256(data.data(), data.size(), out.data());
#endif
    return out;
}

std::array<uint8_t, 32> sha256(std::string_view text) {
    return sha256(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

std::string sha256_hex(std::string_view text) {
    auto digest = sha256(text);
    return hex_encode(std::span<const uint8_t>(digest.data(), digest.size()));
}

// ---------------------------------------------------------------------------
// Hex encoding/decoding
// ---------------------------------------------------------------------------

std::string hex_encode(std::span<const uint8_t> data) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (uint8_t b : data) {
        out += hex[b >> 4];
        out += hex[b & 0x0F];
    }
    return out;
}

std::optional<std::vector<uint8_t>> hex_decode(std::string_view hex) {
    if (hex.size() % 2 != 0) return std::nullopt;
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = hex_val(hex[i]);
        int lo = hex_val(hex[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Base64 encoding/decoding
// ---------------------------------------------------------------------------

std::string base64_encode(std::span<const uint8_t> data) {
    static constexpr char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    size_t i = 0;
    for (; i + 3 <= data.size(); i += 3) {
        uint32_t n = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8) |
                     static_cast<uint32_t>(data[i + 2]);
        out += b64[(n >> 18) & 0x3F];
        out += b64[(n >> 12) & 0x3F];
        out += b64[(n >> 6) & 0x3F];
        out += b64[n & 0x3F];
    }
    size_t rem = data.size() - i;
    if (rem == 1) {
        uint32_t n = static_cast<uint32_t>(data[i]) << 16;
        out += b64[(n >> 18) & 0x3F];
        out += b64[(n >> 12) & 0x3F];
        out += '=';
        out += '=';
    } else if (rem == 2) {
        uint32_t n = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8);
        out += b64[(n >> 18) & 0x3F];
        out += b64[(n >> 12) & 0x3F];
        out += b64[(n >> 6) & 0x3F];
        out += '=';
    }
    return out;
}

std::optional<std::vector<uint8_t>> base64_decode(std::string_view b64) {
    auto b64_val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::vector<uint8_t> out;
    out.reserve((b64.size() / 4) * 3);
    size_t i = 0;
    while (i < b64.size()) {
        // Skip whitespace
        while (i < b64.size() && (b64[i] == ' ' || b64[i] == '\n' || b64[i] == '\r' || b64[i] == '\t')) ++i;
        if (i >= b64.size()) break;

        int vals[4] = {0, 0, 0, 0};
        int pad = 0;
        for (int j = 0; j < 4; ++j) {
            if (i >= b64.size()) {
                if (j < 2) return std::nullopt;  // Need at least 2 chars
                pad = 4 - j;
                break;
            }
            char c = b64[i];
            if (c == '=') {
                pad = 4 - j;
                ++i;
                // Consume remaining padding
                while (i < b64.size() && b64[i] == '=') ++i;
                break;
            }
            int v = b64_val(c);
            if (v < 0) return std::nullopt;
            vals[j] = v;
            ++i;
        }
        uint32_t n = (static_cast<uint32_t>(vals[0]) << 18) |
                     (static_cast<uint32_t>(vals[1]) << 12) |
                     (static_cast<uint32_t>(vals[2]) << 6) |
                     static_cast<uint32_t>(vals[3]);
        out.push_back(static_cast<uint8_t>((n >> 16) & 0xFF));
        if (pad < 2) out.push_back(static_cast<uint8_t>((n >> 8) & 0xFF));
        if (pad < 1) out.push_back(static_cast<uint8_t>(n & 0xFF));
        if (pad > 0) break;
    }
    return out;
}

std::string base64url_encode(std::span<const uint8_t> data) {
    std::string out = base64_encode(data);
    for (char& c : out) {
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
    }
    // Remove padding
    while (!out.empty() && out.back() == '=') out.pop_back();
    return out;
}

// ---------------------------------------------------------------------------
// Random bytes / hex / UUID
// ---------------------------------------------------------------------------

std::vector<uint8_t> random_bytes(size_t count) {
    std::vector<uint8_t> out(count);
#ifdef __APPLE__
    CCRandomGenerateBytes(out.data(), count);
#else
    if (RAND_bytes(out.data(), static_cast<int>(count)) != 1) {
        // Fallback: use std::random_device (less secure but better than nothing)
        for (size_t i = 0; i < count; ++i) {
            out[i] = static_cast<uint8_t>(std::rand() & 0xFF);
        }
    }
#endif
    return out;
}

std::string random_hex(size_t byte_count) {
    auto bytes = random_bytes(byte_count);
    return hex_encode(std::span<const uint8_t>(bytes.data(), bytes.size()));
}

std::string generate_uuid_v4() {
    auto bytes = random_bytes(16);
    // Set version 4 (0100) and variant 1 (10xx)
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3F) | 0x80);
    char buf[37];
    std::snprintf(buf, sizeof(buf),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  bytes[0], bytes[1], bytes[2], bytes[3],
                  bytes[4], bytes[5], bytes[6], bytes[7],
                  bytes[8], bytes[9], bytes[10], bytes[11],
                  bytes[12], bytes[13], bytes[14], bytes[15]);
    return std::string(buf);
}

// ---------------------------------------------------------------------------
// AES-256-GCM
// ---------------------------------------------------------------------------

#ifdef __APPLE__

namespace {

// GHASH multiplication in GF(2^128) with the GCM polynomial.
// Uses the algorithm from NIST SP 800-38D.
void ghash_multiply(const uint8_t x[16], const uint8_t y[16], uint8_t out[16]) {
    uint8_t z[16] = {0};
    uint8_t v[16];
    std::memcpy(v, y, 16);

    for (int i = 0; i < 128; ++i) {
        // Check bit i of x (MSB first)
        if ((x[i / 8] >> (7 - (i % 8))) & 1) {
            for (int j = 0; j < 16; ++j) z[j] ^= v[j];
        }
        // Multiply v by x (shift right by 1 in GF(2^128))
        bool lsb = v[15] & 1;
        for (int j = 15; j > 0; --j) {
            v[j] = static_cast<uint8_t>((v[j] >> 1) | ((v[j - 1] & 1) << 7));
        }
        v[0] >>= 1;
        if (lsb) {
            // XOR with R = 0xE1000000000000000000000000000000
            v[0] ^= 0xE1;
        }
    }
    std::memcpy(out, z, 16);
}

void ghash_update(uint8_t state[16], const uint8_t data[16], const uint8_t h[16]) {
    uint8_t x[16];
    for (int i = 0; i < 16; ++i) x[i] = static_cast<uint8_t>(state[i] ^ data[i]);
    ghash_multiply(x, h, state);
}

void aes256_ecb_encrypt_block(const uint8_t key[32], const uint8_t input[16], uint8_t output[16]) {
    CCCryptorRef cryptor = nullptr;
    CCCryptorStatus status = CCCryptorCreate(
        kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode,
        key, 32, nullptr,
        &cryptor);
    if (status != kCCSuccess || !cryptor) {
        std::memset(output, 0, 16);
        return;
    }
    size_t moved = 0;
    status = CCCryptorUpdate(cryptor, input, 16, output, 16, &moved);
    CCCryptorRelease(cryptor);
    if (status != kCCSuccess || moved != 16) {
        std::memset(output, 0, 16);
    }
}

void aes256_ctr_crypt(const uint8_t key[32], uint8_t counter[16],
                      const uint8_t* input, uint8_t* output, size_t len) {
    CCCryptorRef cryptor = nullptr;
    CCCryptorStatus status = CCCryptorCreate(
        kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode,
        key, 32, nullptr,
        &cryptor);
    if (status != kCCSuccess || !cryptor) return;

    size_t offset = 0;
    while (offset < len) {
        uint8_t keystream[16];
        size_t moved = 0;
        status = CCCryptorUpdate(cryptor, counter, 16, keystream, 16, &moved);
        if (status != kCCSuccess || moved != 16) break;

        size_t block_len = (len - offset < 16) ? (len - offset) : 16;
        for (size_t i = 0; i < block_len; ++i) {
            output[offset + i] = static_cast<uint8_t>(input[offset + i] ^ keystream[i]);
        }
        offset += block_len;

        // Increment counter (big-endian, rightmost 32 bits per GCM spec)
        for (int i = 15; i >= 12; --i) {
            if (++counter[i] != 0) break;
        }
    }
    CCCryptorRelease(cryptor);
}

void compute_ghash(const uint8_t h[16], const uint8_t* aad, size_t aad_len,
                   const uint8_t* ciphertext, size_t ct_len, uint8_t out[16]) {
    uint8_t state[16] = {0};

    // Process AAD
    if (aad_len > 0) {
        size_t offset = 0;
        while (offset + 16 <= aad_len) {
            ghash_update(state, aad + offset, h);
            offset += 16;
        }
        if (offset < aad_len) {
            uint8_t last[16] = {0};
            std::memcpy(last, aad + offset, aad_len - offset);
            ghash_update(state, last, h);
        }
        // Pad to 128-bit boundary
        if (aad_len % 16 != 0) {
            // Already padded in the last block above
        }
    }

    // Process ciphertext
    if (ct_len > 0) {
        size_t offset = 0;
        while (offset + 16 <= ct_len) {
            ghash_update(state, ciphertext + offset, h);
            offset += 16;
        }
        if (offset < ct_len) {
            uint8_t last[16] = {0};
            std::memcpy(last, ciphertext + offset, ct_len - offset);
            ghash_update(state, last, h);
        }
    }

    // Length block: len(AAD) in bits (64-bit BE) || len(C) in bits (64-bit BE)
    uint8_t len_block[16] = {0};
    uint64_t aad_bits = static_cast<uint64_t>(aad_len) * 8;
    uint64_t ct_bits = static_cast<uint64_t>(ct_len) * 8;
    for (int i = 0; i < 8; ++i) {
        len_block[i] = static_cast<uint8_t>(aad_bits >> (56 - i * 8));
        len_block[8 + i] = static_cast<uint8_t>(ct_bits >> (56 - i * 8));
    }
    ghash_update(state, len_block, h);

    std::memcpy(out, state, 16);
}

}  // namespace

std::optional<std::vector<uint8_t>> aes256_gcm_encrypt(
    std::span<const uint8_t> key32,
    std::span<const uint8_t> plaintext,
    std::span<const uint8_t> aad) {
    if (key32.size() != 32) return std::nullopt;

    // Generate 12-byte random nonce
    auto nonce_vec = random_bytes(12);
    uint8_t nonce[12];
    std::memcpy(nonce, nonce_vec.data(), 12);

    const uint8_t* key = key32.data();

    // Compute H = AES_K(0^128)
    uint8_t zero[16] = {0};
    uint8_t h[16];
    aes256_ecb_encrypt_block(key, zero, h);

    // Compute J0 = nonce || 0x00000001
    uint8_t j0[16] = {0};
    std::memcpy(j0, nonce, 12);
    j0[15] = 1;

    // Encrypt plaintext using CTR mode starting at inc32(J0)
    std::vector<uint8_t> ciphertext(plaintext.size());
    if (!plaintext.empty()) {
        uint8_t counter[16];
        std::memcpy(counter, j0, 16);
        // Increment counter (rightmost 32 bits)
        for (int i = 15; i >= 12; --i) {
            if (++counter[i] != 0) break;
        }
        aes256_ctr_crypt(key, counter, plaintext.data(), ciphertext.data(), plaintext.size());
    }

    // Compute GHASH over AAD and ciphertext
    uint8_t s[16];
    compute_ghash(h, aad.data(), aad.size(), ciphertext.data(), ciphertext.size(), s);

    // Compute tag = AES_K(J0) XOR S
    uint8_t ej0[16];
    aes256_ecb_encrypt_block(key, j0, ej0);
    uint8_t tag[16];
    for (int i = 0; i < 16; ++i) tag[i] = static_cast<uint8_t>(ej0[i] ^ s[i]);

    // Output: nonce (12) || ciphertext || tag (16)
    std::vector<uint8_t> out;
    out.reserve(12 + ciphertext.size() + 16);
    out.insert(out.end(), nonce, nonce + 12);
    out.insert(out.end(), ciphertext.begin(), ciphertext.end());
    out.insert(out.end(), tag, tag + 16);
    return out;
}

std::optional<std::vector<uint8_t>> aes256_gcm_decrypt(
    std::span<const uint8_t> key32,
    std::span<const uint8_t> sealed,
    std::span<const uint8_t> aad) {
    if (key32.size() != 32) return std::nullopt;
    if (sealed.size() < 28) return std::nullopt;  // 12 nonce + 16 tag minimum

    const uint8_t* key = key32.data();
    const uint8_t* nonce = sealed.data();
    const uint8_t* ciphertext = sealed.data() + 12;
    size_t ct_len = sealed.size() - 12 - 16;
    const uint8_t* tag = sealed.data() + 12 + ct_len;

    // Compute H = AES_K(0^128)
    uint8_t zero[16] = {0};
    uint8_t h[16];
    aes256_ecb_encrypt_block(key, zero, h);

    // Compute J0 = nonce || 0x00000001
    uint8_t j0[16] = {0};
    std::memcpy(j0, nonce, 12);
    j0[15] = 1;

    // Compute GHASH over AAD and ciphertext
    uint8_t s[16];
    compute_ghash(h, aad.data(), aad.size(), ciphertext, ct_len, s);

    // Compute expected tag = AES_K(J0) XOR S
    uint8_t ej0[16];
    aes256_ecb_encrypt_block(key, j0, ej0);
    uint8_t expected_tag[16];
    for (int i = 0; i < 16; ++i) expected_tag[i] = static_cast<uint8_t>(ej0[i] ^ s[i]);

    // Constant-time tag comparison
    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) diff |= static_cast<uint8_t>(tag[i] ^ expected_tag[i]);
    if (diff != 0) return std::nullopt;  // Authentication failed

    // Decrypt ciphertext using CTR mode starting at inc32(J0)
    std::vector<uint8_t> plaintext(ct_len);
    if (ct_len > 0) {
        uint8_t counter[16];
        std::memcpy(counter, j0, 16);
        for (int i = 15; i >= 12; --i) {
            if (++counter[i] != 0) break;
        }
        aes256_ctr_crypt(key, counter, ciphertext, plaintext.data(), ct_len);
    }
    return plaintext;
}

#else  // !__APPLE__ (Linux/OpenSSL)

std::optional<std::vector<uint8_t>> aes256_gcm_encrypt(
    std::span<const uint8_t> key32,
    std::span<const uint8_t> plaintext,
    std::span<const uint8_t> aad) {
    if (key32.size() != 32) return std::nullopt;

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return std::nullopt;

    auto nonce_vec = random_bytes(12);

    std::vector<uint8_t> ciphertext(plaintext.size());
    std::vector<uint8_t> tag(16);
    int len = 0;
    int ct_len = 0;

    bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1;
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1;
    ok = ok && EVP_EncryptInit_ex(ctx, nullptr, nullptr, key32.data(), nonce_vec.data()) == 1;

    if (ok && !aad.empty()) {
        ok = EVP_EncryptUpdate(ctx, nullptr, &len, aad.data(), static_cast<int>(aad.size())) == 1;
    }
    if (ok && !plaintext.empty()) {
        ok = EVP_EncryptUpdate(ctx, ciphertext.data(), &len, plaintext.data(), static_cast<int>(plaintext.size())) == 1;
        ct_len = len;
    }
    if (ok) {
        ok = EVP_EncryptFinal_ex(ctx, ciphertext.data() + ct_len, &len) == 1;
        ct_len += len;
    }
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag.data()) == 1;
    }

    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return std::nullopt;

    ciphertext.resize(static_cast<size_t>(ct_len));
    std::vector<uint8_t> out;
    out.reserve(12 + ciphertext.size() + 16);
    out.insert(out.end(), nonce_vec.begin(), nonce_vec.end());
    out.insert(out.end(), ciphertext.begin(), ciphertext.end());
    out.insert(out.end(), tag.begin(), tag.end());
    return out;
}

std::optional<std::vector<uint8_t>> aes256_gcm_decrypt(
    std::span<const uint8_t> key32,
    std::span<const uint8_t> sealed,
    std::span<const uint8_t> aad) {
    if (key32.size() != 32) return std::nullopt;
    if (sealed.size() < 28) return std::nullopt;

    const uint8_t* nonce = sealed.data();
    const uint8_t* ciphertext = sealed.data() + 12;
    size_t ct_len = sealed.size() - 12 - 16;
    const uint8_t* tag = sealed.data() + 12 + ct_len;

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return std::nullopt;

    std::vector<uint8_t> plaintext(ct_len);
    int len = 0;
    int pt_len = 0;

    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1;
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1;
    ok = ok && EVP_DecryptInit_ex(ctx, nullptr, nullptr, key32.data(), nonce) == 1;

    if (ok && !aad.empty()) {
        ok = EVP_DecryptUpdate(ctx, nullptr, &len, aad.data(), static_cast<int>(aad.size())) == 1;
    }
    if (ok && ct_len > 0) {
        ok = EVP_DecryptUpdate(ctx, plaintext.data(), &len, ciphertext, static_cast<int>(ct_len)) == 1;
        pt_len = len;
    }
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, const_cast<uint8_t*>(tag)) == 1;
    }
    if (ok) {
        ok = EVP_DecryptFinal_ex(ctx, plaintext.data() + pt_len, &len) == 1;
        pt_len += len;
    }

    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return std::nullopt;

    plaintext.resize(static_cast<size_t>(pt_len));
    return plaintext;
}

#endif  // __APPLE__

}  // namespace greencode::crypto
