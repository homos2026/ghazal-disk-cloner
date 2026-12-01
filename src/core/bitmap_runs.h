#pragma once
#include <cstdint>
#include <vector>

namespace ghazal {

struct ExtentRun {
    uint64_t offset_bytes = 0;
    uint64_t length_bytes = 0;
};

/// Parses a Windows FSCTL_GET_VOLUME_BITMAP bitmask (1 bit per cluster, LSB first)
/// into coalesced byte extents. Adjacent allocated clusters separated by at most
/// `merge_gap_bytes` are merged to keep sequential disk I/O fast.
std::vector<ExtentRun> build_extents_from_bitmap(
    const uint8_t* bitmap_bytes,
    uint64_t total_clusters,
    uint32_t cluster_size,
    uint64_t merge_gap_bytes = 65536ULL);

/// Splits extents cleanly so no single extent exceeds `max_chunk_bytes`.
std::vector<ExtentRun> chunk_extents(
    const std::vector<ExtentRun>& extents,
    uint32_t max_chunk_bytes);

/// Generates uniform sequential chunks for full raw sector-by-sector imaging.
std::vector<ExtentRun> build_raw_extents(
    uint64_t total_bytes,
    uint32_t chunk_bytes);

}  // namespace ghazal
