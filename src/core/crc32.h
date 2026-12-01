#pragma once
#include <cstddef>
#include <cstdint>

namespace ghazal {

/// Computes standard IEEE 802.3 CRC-32 checksum incrementally.
uint32_t crc32_update(uint32_t crc, const void* data, size_t len) noexcept;

/// Computes CRC-32 for a single buffer.
inline uint32_t crc32_compute(const void* data, size_t len) noexcept {
    return crc32_update(0, data, len);
}

}  // namespace ghazal
