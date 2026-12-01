#pragma once
#ifdef _WIN32
#include "core/partition_planner.h"
#include <cstdint>
#include <functional>
#include <string>

namespace ghazal {

using LogCallback = std::function<void(const std::string&)>;

/// Dismounts all mounted volumes on `disk_index`, wipes the partition table,
/// and creates clean MBR or GPT partitions matching `plan`.
bool initialize_and_partition_target_disk(
    uint32_t target_disk_index,
    const TargetLayoutPlan& plan,
    bool regenerate_disk_ids,
    const LogCallback& log_cb,
    std::string& err_out);

/// Assigns temporary letters, extends NTFS Windows volume if expanded, and fixes
/// Legacy BIOS (MBR/bootsect/bcdboot) or UEFI (GPT EFI/bcdboot) boot files.
bool repair_target_boot_and_extend_fs(
    uint32_t target_disk_index,
    const TargetLayoutPlan& plan,
    const LogCallback& log_cb,
    std::string& err_out);

}  // namespace ghazal
#endif
