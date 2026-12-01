#pragma once
#ifdef _WIN32
#include "core/gzimg_format.h"
#include <cstdint>
#include <string>
#include <vector>

namespace ghazal {

struct WinPartitionInfo {
    uint32_t partition_number = 0;
    uint64_t offset_bytes = 0;
    uint64_t size_bytes = 0;
    uint64_t used_bytes = 0;
    uint32_t mbr_type = 0;
    bool boot_active = false;
    std::array<uint8_t, 16> gpt_type_guid{};
    std::array<uint8_t, 16> gpt_part_guid{};
    uint64_t gpt_attributes = 0;
    GzPartitionRole role = kRoleUnknown;
    std::string fs_type;
    std::string label;
    std::string letter;         // e.g. "C" or ""
    std::wstring volume_guid;   // e.g. "\\\\?\\Volume{...}" (without trailing slash)
    bool is_system_drive = false;
};

struct WinDiskInfo {
    uint32_t disk_index = 0;
    uint64_t size_bytes = 0;
    uint32_t sector_size = 512;
    GzPartitionStyle style = kPartStyleUnknown;
    uint32_t mbr_signature = 0;
    std::array<uint8_t, 16> gpt_disk_guid{};
    std::string model;
    std::string serial;
    std::string bus_type_name;  // "NVMe", "SATA", "USB", etc.
    bool is_removable = false;
    bool is_boot_os_disk = false;
    std::vector<WinPartitionInfo> partitions;
};

bool enumerate_physical_disks(std::vector<WinDiskInfo>& out_disks);
bool build_gz_disk_meta(const WinDiskInfo& disk, GzDiskMeta& out_meta);

}  // namespace ghazal
#endif
