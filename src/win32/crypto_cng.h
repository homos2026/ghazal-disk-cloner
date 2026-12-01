#pragma once
#ifdef _WIN32
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ghazal {

/// Streaming SHA-256 wrapper backed by Windows CNG (bcrypt.dll, Win7+).
class Sha256Hasher {
public:
    Sha256Hasher();
    ~Sha256Hasher();
    Sha256Hasher(const Sha256Hasher&) = delete;
    Sha256Hasher& operator=(const Sha256Hasher&) = delete;

    bool ok() const noexcept { return valid_; }
    bool update(const void* data, size_t len);
    std::array<uint8_t, 32> finish();

private:
    void* alg_ = nullptr;
    void* hash_ = nullptr;
    std::vector<uint8_t> hash_obj_;
    bool valid_ = false;
};

/// Reusable AES-256-GCM context (thread-safe when each worker creates one from the key).
class AesGcmKey {
public:
    AesGcmKey() = default;
    ~AesGcmKey();
    AesGcmKey(const AesGcmKey&) = delete;
    AesGcmKey& operator=(const AesGcmKey&) = delete;

    bool init(const std::array<uint8_t, 32>& key);
    bool encrypt(const uint8_t nonce[12], const void* plain, size_t plain_len,
                 std::vector<uint8_t>& cipher_out, uint8_t tag_out[16]) const;
    bool decrypt(const uint8_t nonce[12], const uint8_t tag[16], const void* cipher,
                 size_t cipher_len, std::vector<uint8_t>& plain_out) const;

private:
    void* alg_ = nullptr;
    void* key_ = nullptr;
    std::vector<uint8_t> key_obj_;
};

bool random_bytes(uint8_t* out, size_t len);

bool derive_key_pbkdf2(
    const std::string& password,
    const uint8_t* salt,
    size_t salt_len,
    uint32_t iterations,
    std::array<uint8_t, 32>& out_key);

}  // namespace ghazal
#endif
