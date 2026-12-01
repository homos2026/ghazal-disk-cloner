#include "core/partition_planner.h"
#include <algorithm>

namespace ghazal {
namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;
constexpr uint64_t kAlignBytes = kMiB;  // Standard Windows Vista+/7/10/11 1 MiB alignment

uint64_t align_up(uint64_t v, uint64_t a) noexcept {
    return ((v + a - 1ULL) / a) * a;
}

uint64_t align_down(uint64_t v, uint64_t a) noexcept {
    return (v / a) * a;
}

bool is_fixed_boot_role(GzPartitionRole r) noexcept {
    return r == kRoleEfi || r == kRoleMsr || r == kRoleSystemReserved || r == kRoleRecovery;
}

}  // namespace

TargetLayoutPlan compute_target_layout(
    const GzDiskMeta& source,
    uint64_t target_disk_bytes,
    uint32_t target_sector_size,
    bool auto_resize_os) {
    TargetLayoutPlan plan;
    plan.style = source.style;
    plan.target_disk_bytes = target_disk_bytes;
    plan.sector_size = target_sector_size ? target_sector_size : 512;

    if (source.partitions.empty()) {
        plan.error = "Source disk image contains zero partitions.";
        return plan;
    }
    if (target_disk_bytes < 64ULL * kMiB) {
        plan.error = "Target disk is too small (< 64 MB).";
        return plan;
    }

    // Reserve space at start (1 MiB) and tail (1 MiB for backup GPT header & alignment).
    const uint64_t tail_reserve = (source.style == kPartStyleGpt) ? kMiB : 0ULL;
    if (target_disk_bytes <= kAlignBytes + tail_reserve) {
        plan.error = "Target disk geometry is invalid.";
        return plan;
    }
    const uint64_t usable_end = align_down(target_disk_bytes - tail_reserve, kAlignBytes);

    // Pick which partition gets auto-resized: prefer kRoleWindowsOs, else largest NTFS/Data.
    int resize_idx = -1;
    if (auto_resize_os) {
        for (size_t i = 0; i < source.partitions.size(); ++i) {
            if (source.partitions[i].role == kRoleWindowsOs) {
                resize_idx = static_cast<int>(i);
                break;
            }
        }
        if (resize_idx < 0) {
            uint64_t best_sz = 0;
            for (size_t i = 0; i < source.partitions.size(); ++i) {
                const auto& p = source.partitions[i];
                if (!is_fixed_boot_role(p.role) && p.size_bytes > best_sz) {
                    best_sz = p.size_bytes;
                    resize_idx = static_cast<int>(i);
                }
            }
        }
    }

    if (!auto_resize_os || resize_idx < 0) {
        // 1:1 exact layout preserving source offsets & sizes.
        uint64_t max_end = 0;
        for (const auto& p : source.partitions) {
            PlannedPartition pp;
            pp.source_index = p.index;
            pp.target_offset_bytes = p.offset_bytes;
            pp.target_size_bytes = p.size_bytes;
            pp.source_meta = p;
            max_end = std::max(max_end, p.offset_bytes + p.size_bytes);
            plan.partitions.push_back(std::move(pp));
        }
        if (max_end > target_disk_bytes - tail_reserve) {
            plan.error = "Target disk is smaller than source partition layout; enable Auto-Resize.";
            plan.partitions.clear();
            return plan;
        }
        plan.ok = true;
        return plan;
    }

    // Calculate fixed sum of non-resized partitions (aligned to 1 MiB, except small MSR).
    uint64_t non_resized_sum = 0;
    for (size_t i = 0; i < source.partitions.size(); ++i) {
        if (static_cast<int>(i) == resize_idx) continue;
        const auto& p = source.partitions[i];
        const uint64_t sz = (p.role == kRoleMsr) ? p.size_bytes : align_up(p.size_bytes, kAlignBytes);
        non_resized_sum += sz;
    }

    const uint64_t total_usable = usable_end - kAlignBytes;
    if (non_resized_sum + 64ULL * kMiB > total_usable) {
        plan.error = "Target disk cannot hold even system boot partitions plus minimum OS space.";
        return plan;
    }

    const auto& os_src = source.partitions[static_cast<size_t>(resize_idx)];
    const uint64_t min_os_needed = align_up(
        std::max<uint64_t>(os_src.used_bytes + (os_src.used_bytes / 10ULL) + 128ULL * kMiB, 512ULL * kMiB),
        kAlignBytes);

    uint64_t available_for_os = align_down(total_usable - non_resized_sum, kAlignBytes);

    // Do not force shrinking if source fits and target is only slightly different? No:
    // If target >= source disk, expand OS partition to fill remaining space cleanly.
    // If target < source disk, ensure used_bytes fits safely.
    if (available_for_os < os_src.used_bytes + 64ULL * kMiB) {
        plan.error = "Target disk is smaller than the actual used data on the Windows/OS partition.";
        return plan;
    }

    uint64_t new_os_size = available_for_os;
    if (source.source_disk_bytes > 0 && target_disk_bytes >= source.source_disk_bytes) {
        new_os_size = std::max(available_for_os, align_up(os_src.size_bytes, kAlignBytes));
    }

    // Pack partitions cleanly from 1 MiB (respecting MSR 16 MiB tight placement or 1 MiB alignment).
    uint64_t cursor = kAlignBytes;
    for (size_t i = 0; i < source.partitions.size(); ++i) {
        const auto& p = source.partitions[i];
        PlannedPartition pp;
        pp.source_index = p.index;
        pp.source_meta = p;

        if (p.role == kRoleMsr) {
            pp.target_offset_bytes = cursor;
            pp.target_size_bytes = p.size_bytes;
            cursor = align_up(cursor + p.size_bytes, kAlignBytes);
        } else if (static_cast<int>(i) == resize_idx) {
            cursor = align_up(cursor, kAlignBytes);
            pp.target_offset_bytes = cursor;
            pp.target_size_bytes = new_os_size;
            pp.needs_fs_extend = (new_os_size > p.size_bytes);
            pp.needs_fs_shrink_warning = (new_os_size < p.size_bytes);
            cursor += new_os_size;
        } else {
            cursor = align_up(cursor, kAlignBytes);
            pp.target_offset_bytes = cursor;
            pp.target_size_bytes = align_up(p.size_bytes, kAlignBytes);
            cursor += pp.target_size_bytes;
        }
        plan.partitions.push_back(std::move(pp));
    }

    if (cursor > usable_end) {
        // Trim OS partition in 1 MiB steps if rounding slack pushed cursor past usable_end.
        auto& os_plan = plan.partitions[static_cast<size_t>(resize_idx)];
        const uint64_t over = align_up(cursor - usable_end, kAlignBytes);
        if (os_plan.target_size_bytes > over + min_os_needed / 2) {
            os_plan.target_size_bytes -= over;
            for (size_t i = static_cast<size_t>(resize_idx) + 1; i < plan.partitions.size(); ++i) {
                plan.partitions[i].target_offset_bytes -= over;
            }
        } else {
            plan.error = "Computed partition layout exceeds target disk boundary.";
            plan.partitions.clear();
            return plan;
        }
    }

    plan.ok = true;
    return plan;
}

}  // namespace ghazal
