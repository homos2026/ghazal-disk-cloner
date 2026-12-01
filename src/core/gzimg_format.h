#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ghazal {

inline constexpr uint8_t kGzMagic[8] = {'G', 'Z', 'I', 'M', 'G', '0', '0', '1'};
inline constexpr uint32_t kGzFormatVersion = 1;
inline constexpr uint32_t kGzDefaultChunkBytes = 4U * 1024U * 1024U;  // 4 MB

enum GzCompression : uint32_t {
    kCompressNone = 0,            // Raw / maximum NVMe speed
    kCompressZstdFast = 1,        // Zstd level 1
    kCompressZstdBal = 2,         // Zstd level 5 (balanced compact, recommended)
    kCompressZstdMax = 3,         // Zstd level 9 (smallest image)
    kCompressZstdUltraFast = 4,   // Zstd level -2 (ultra-fast CPU)
};

enum GzPartitionStyle : uint32_t {
    kPartStyleUnknown = 0,
    kPartStyleMbr = 1,
    kPartStyleGpt = 2,
};

enum GzPartitionRole : uint32_t {
    kRoleUnknown = 0,
    kRoleEfi = 1,
    kRoleMsr = 2,
    kRoleSystemReserved = 3,
    kRoleWindowsOs = 4,
    kRoleRecovery = 5,
    kRoleData = 6,
};

enum GzHeaderFlags : uint32_t {
    kFlagEncrypted = 1U << 0,
    kFlagUefiGpt = 1U << 1,
    kFlagRawSectorMode = 1U << 2,
    kFlagVerified = 1U << 3,
};

enum GzChunkFlags : uint32_t {
    kChunkCompressed = 1U << 0,
    kChunkEncrypted = 1U << 1,
    kChunkZeroFill = 1U << 2,
};

#pragma pack(push, 1)
struct GzFileHeader {
    uint8_t magic[8]{};
    uint32_t version = kGzFormatVersion;
    uint32_t flags = 0;
    uint32_t compression = kCompressZstdFast;
    uint32_t chunk_size = kGzDefaultChunkBytes;
    uint32_t sector_size = 512;
    uint32_t partition_style = kPartStyleUnknown;
    uint64_t source_disk_bytes = 0;
    uint64_t created_unix_utc = 0;
    uint64_t metadata_offset = 0;
    uint64_t metadata_size = 0;
    uint64_t index_offset = 0;
    uint32_t index_count = 0;
    uint32_t kdf_iterations = 0;
    uint8_t salt[16]{};
    uint8_t toc_sha256[32]{};
    uint8_t reserved[16]{};
};

struct GzChunkHeader {
    uint32_t partition_index = 0;
    uint32_t flags = 0;
    uint64_t rel_offset_bytes = 0;
    uint32_t raw_size = 0;
    uint32_t stored_size = 0;
    uint32_t crc32 = 0;
    uint8_t nonce[12]{};
    uint8_t tag[16]{};
};

struct GzChunkIndexEntry {
    uint32_t partition_index = 0;
    uint32_t reserved = 0;
    uint64_t file_offset = 0;
    uint64_t rel_offset_bytes = 0;
    uint32_t raw_size = 0;
    uint32_t stored_size = 0;
};
#pragma pack(pop)

static_assert(sizeof(GzFileHeader) == 144, "GzFileHeader must remain 144 bytes");
static_assert(sizeof(GzChunkHeader) == 56, "GzChunkHeader must remain 56 bytes");
static_assert(sizeof(GzChunkIndexEntry) == 32, "GzChunkIndexEntry must remain 32 bytes");

struct GzPartitionMeta {
    uint32_t index = 0;
    uint64_t offset_bytes = 0;
    uint64_t size_bytes = 0;
    uint64_t used_bytes = 0;
    uint32_t sector_size = 512;
    uint32_t mbr_type = 0;
    bool boot_active = false;
    std::array<uint8_t, 16> gpt_type_guid{};
    std::array<uint8_t, 16> gpt_part_guid{};
    uint64_t gpt_attributes = 0;
    GzPartitionRole role = kRoleUnknown;
    std::string fs_type;   // "NTFS", "FAT32", "EXFAT", "RAW"
    std::string label;     // UTF-8 volume label
    std::string letter;    // Original drive letter hint e.g. "C"
    bool used_bitmap_mode = false;
    uint64_t payload_uncompressed_bytes = 0;
    std::array<uint8_t, 32> payload_sha256{};
};

struct GzDiskMeta {
    uint64_t source_disk_bytes = 0;
    uint32_t sector_size = 512;
    GzPartitionStyle style = kPartStyleUnknown;
    uint32_t mbr_signature = 0;
    std::array<uint8_t, 16> gpt_disk_guid{};
    std::string disk_model;
    std::string os_description;
    std::vector<uint8_t> mbr_and_gpt_header_blob;  // First 34 sectors (e.g. 17KB) preserved verbatim
    std::vector<GzPartitionMeta> partitions;
};

/// Maps GzCompression enum to Zstandard integer level.
int zstd_level_for(GzCompression mode) noexcept;

/// Serializes GzDiskMeta into a compact binary buffer (deterministic, little-endian).
std::vector<uint8_t> serialize_disk_meta(const GzDiskMeta& meta);

/// Deserializes GzDiskMeta from binary buffer. Returns false if malformed.
bool deserialize_disk_meta(const uint8_t* data, size_t len, GzDiskMeta& out);

/// Serializes / deserializes the chunk index table.
std::vector<uint8_t> serialize_chunk_index(const std::vector<GzChunkIndexEntry>& entries);
bool deserialize_chunk_index(const uint8_t* data, size_t len, uint32_t count,
                             std::vector<GzChunkIndexEntry>& out);

}  // namespace ghazal
