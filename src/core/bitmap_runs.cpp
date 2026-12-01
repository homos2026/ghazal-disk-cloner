#include "core/bitmap_runs.h"
#include <algorithm>

namespace ghazal {

std::vector<ExtentRun> build_extents_from_bitmap(
    const uint8_t* bitmap_bytes,
    uint64_t total_clusters,
    uint32_t cluster_size,
    uint64_t merge_gap_bytes) {
    std::vector<ExtentRun> raw_runs;
    if (!bitmap_bytes || total_clusters == 0 || cluster_size == 0) {
        return raw_runs;
    }

    bool in_run = false;
    uint64_t run_start_cluster = 0;

    for (uint64_t c = 0; c < total_clusters; ++c) {
        const uint8_t b = bitmap_bytes[c >> 3U];
        const bool used = ((b >> (c & 7U)) & 1U) != 0;
        if (used) {
            if (!in_run) {
                in_run = true;
                run_start_cluster = c;
            }
        } else if (in_run) {
            raw_runs.push_back(ExtentRun{
                run_start_cluster * static_cast<uint64_t>(cluster_size),
                (c - run_start_cluster) * static_cast<uint64_t>(cluster_size),
            });
            in_run = false;
        }
    }
    if (in_run) {
        raw_runs.push_back(ExtentRun{
            run_start_cluster * static_cast<uint64_t>(cluster_size),
            (total_clusters - run_start_cluster) * static_cast<uint64_t>(cluster_size),
        });
    }

    if (raw_runs.empty() || merge_gap_bytes == 0) {
        return raw_runs;
    }

    std::vector<ExtentRun> merged;
    merged.reserve(raw_runs.size());
    merged.push_back(raw_runs.front());
    for (size_t i = 1; i < raw_runs.size(); ++i) {
        auto& prev = merged.back();
        const uint64_t prev_end = prev.offset_bytes + prev.length_bytes;
        const auto& cur = raw_runs[i];
        if (cur.offset_bytes <= prev_end + merge_gap_bytes) {
            prev.length_bytes = (cur.offset_bytes + cur.length_bytes) - prev.offset_bytes;
        } else {
            merged.push_back(cur);
        }
    }
    return merged;
}

std::vector<ExtentRun> chunk_extents(
    const std::vector<ExtentRun>& extents,
    uint32_t max_chunk_bytes) {
    std::vector<ExtentRun> out;
    if (max_chunk_bytes == 0) {
        return out;
    }
    for (const auto& ex : extents) {
        uint64_t off = ex.offset_bytes;
        uint64_t rem = ex.length_bytes;
        while (rem > 0) {
            const uint64_t piece = std::min<uint64_t>(rem, max_chunk_bytes);
            out.push_back(ExtentRun{off, piece});
            off += piece;
            rem -= piece;
        }
    }
    return out;
}

std::vector<ExtentRun> build_raw_extents(
    uint64_t total_bytes,
    uint32_t chunk_bytes) {
    std::vector<ExtentRun> out;
    if (total_bytes == 0 || chunk_bytes == 0) {
        return out;
    }
    const uint64_t count = (total_bytes + chunk_bytes - 1ULL) / chunk_bytes;
    out.reserve(static_cast<size_t>(std::min<uint64_t>(count, 1000000ULL)));
    uint64_t off = 0;
    while (off < total_bytes) {
        const uint64_t piece = std::min<uint64_t>(chunk_bytes, total_bytes - off);
        out.push_back(ExtentRun{off, piece});
        off += piece;
    }
    return out;
}

}  // namespace ghazal
