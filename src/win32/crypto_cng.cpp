#ifdef _WIN32
#include "win32/win_common.h"
#include "win32/crypto_cng.h"
#include <bcrypt.h>

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif

namespace ghazal {

Sha256Hasher::Sha256Hasher() {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        return;
    }
    DWORD obj_len = 0, got = 0;
    if (!NT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH,
                                      reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &got, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return;
    }
    hash_obj_.resize(obj_len);
    if (!NT_SUCCESS(BCryptCreateHash(alg, &hash, hash_obj_.data(), obj_len, nullptr, 0, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return;
    }
    alg_ = alg;
    hash_ = hash;
    valid_ = true;
}

Sha256Hasher::~Sha256Hasher() {
    if (hash_) BCryptDestroyHash(reinterpret_cast<BCRYPT_HASH_HANDLE>(hash_));
    if (alg_) BCryptCloseAlgorithmProvider(reinterpret_cast<BCRYPT_ALG_HANDLE>(alg_), 0);
}

bool Sha256Hasher::update(const void* data, size_t len) {
    if (!valid_) return false;
    if (len == 0) return true;
    return NT_SUCCESS(BCryptHashData(
        reinterpret_cast<BCRYPT_HASH_HANDLE>(hash_),
        const_cast<PUCHAR>(static_cast<const uint8_t*>(data)),
        static_cast<ULONG>(len), 0));
}

std::array<uint8_t, 32> Sha256Hasher::finish() {
    std::array<uint8_t, 32> out{};
    if (!valid_) return out;
    BCryptFinishHash(reinterpret_cast<BCRYPT_HASH_HANDLE>(hash_), out.data(), 32, 0);
    return out;
}

AesGcmKey::~AesGcmKey() {
    if (key_) BCryptDestroyKey(reinterpret_cast<BCRYPT_KEY_HANDLE>(key_));
    if (alg_) BCryptCloseAlgorithmProvider(reinterpret_cast<BCRYPT_ALG_HANDLE>(alg_), 0);
}

bool AesGcmKey::init(const std::array<uint8_t, 32>& key) {
    if (key_) { BCryptDestroyKey(reinterpret_cast<BCRYPT_KEY_HANDLE>(key_)); key_ = nullptr; }
    if (alg_) { BCryptCloseAlgorithmProvider(reinterpret_cast<BCRYPT_ALG_HANDLE>(alg_), 0); alg_ = nullptr; }

    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
        return false;
    }
    if (!NT_SUCCESS(BCryptSetProperty(
            alg, BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
            sizeof(BCRYPT_CHAIN_MODE_GCM), 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    DWORD obj_len = 0, got = 0;
    if (!NT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH,
                                      reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &got, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    key_obj_.resize(obj_len);
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!NT_SUCCESS(BCryptGenerateSymmetricKey(
            alg, &hKey, key_obj_.data(), obj_len,
            const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    alg_ = alg;
    key_ = hKey;
    return true;
}

bool AesGcmKey::encrypt(const uint8_t nonce[12], const void* plain, size_t plain_len,
                        std::vector<uint8_t>& cipher_out, uint8_t tag_out[16]) const {
    if (!key_) return false;
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth_info;
    BCRYPT_INIT_AUTH_MODE_INFO(auth_info);
    auth_info.pbNonce = const_cast<PUCHAR>(nonce);
    auth_info.cbNonce = 12;
    auth_info.pbTag = tag_out;
    auth_info.cbTag = 16;

    cipher_out.resize(plain_len);
    ULONG res_len = 0;
    NTSTATUS st = BCryptEncrypt(
        reinterpret_cast<BCRYPT_KEY_HANDLE>(key_),
        const_cast<PUCHAR>(static_cast<const uint8_t*>(plain)),
        static_cast<ULONG>(plain_len),
        &auth_info,
        nullptr, 0,
        cipher_out.data(),
        static_cast<ULONG>(cipher_out.size()),
        &res_len, 0);
    if (!NT_SUCCESS(st)) return false;
    cipher_out.resize(res_len);
    return true;
}

bool AesGcmKey::decrypt(const uint8_t nonce[12], const uint8_t tag[16], const void* cipher,
                        size_t cipher_len, std::vector<uint8_t>& plain_out) const {
    if (!key_) return false;
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth_info;
    BCRYPT_INIT_AUTH_MODE_INFO(auth_info);
    auth_info.pbNonce = const_cast<PUCHAR>(nonce);
    auth_info.cbNonce = 12;
    auth_info.pbTag = const_cast<PUCHAR>(tag);
    auth_info.cbTag = 16;

    plain_out.resize(cipher_len);
    ULONG res_len = 0;
    NTSTATUS st = BCryptDecrypt(
        reinterpret_cast<BCRYPT_KEY_HANDLE>(key_),
        const_cast<PUCHAR>(static_cast<const uint8_t*>(cipher)),
        static_cast<ULONG>(cipher_len),
        &auth_info,
        nullptr, 0,
        plain_out.data(),
        static_cast<ULONG>(plain_out.size()),
        &res_len, 0);
    if (!NT_SUCCESS(st)) return false;
    plain_out.resize(res_len);
    return true;
}

bool random_bytes(uint8_t* out, size_t len) {
    if (len == 0) return true;
    return NT_SUCCESS(BCryptGenRandom(nullptr, out, static_cast<ULONG>(len),
                                      BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

bool derive_key_pbkdf2(
    const std::string& password,
    const uint8_t* salt,
    size_t salt_len,
    uint32_t iterations,
    std::array<uint8_t, 32>& out_key) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM,
                                                nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
        return false;
    }
    NTSTATUS st = BCryptDeriveKeyPBKDF2(
        alg,
        const_cast<PUCHAR>(reinterpret_cast<const uint8_t*>(password.data())),
        static_cast<ULONG>(password.size()),
        const_cast<PUCHAR>(salt),
        static_cast<ULONG>(salt_len),
        static_cast<ULONGLONG>(iterations),
        out_key.data(),
        static_cast<ULONG>(out_key.size()),
        0);
    BCryptCloseAlgorithmProvider(alg, 0);
    return NT_SUCCESS(st);
}

}  // namespace ghazal
#endif
