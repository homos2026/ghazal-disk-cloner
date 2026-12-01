#pragma once
#include "core/gzimg_format.h"
#include <string>
#include <vector>

namespace ghazal {

struct PlannedPartition {
    uint32_t source_index = 0;
    uint64_t target_offset_bytes = 0;
    uint64_t target_size_bytes = 0;
    bool needs_fs_extend = false;
    bool needs_fs_shrink_warning = false;
    GzPartitionMeta source_meta;
};

struct TargetLayoutPlan {
    bool ok = false;
    std::string error;
    GzPartitionStyle style = kPartStyleUnknown;
    uint64_t target_disk_bytes = 0;
    uint32_t sector_size = 512;
    std::vector<PlannedPartition> partitions;
};

/// Computes 1MB-aligned target partition offsets and sizes for both smaller and
/// larger target disks, preserving EFI/MSR/System Reserved/Recovery partitions
/// while resizing the main Windows OS (or largest NTFS/Data) partition cleanly.
TargetLayoutPlan compute_target_layout(
    const GzDiskMeta& source,
    uint64_t target_disk_bytes,
    uint32_t target_sector_size,
    bool auto_resize_os);

}  // namespace ghazal
