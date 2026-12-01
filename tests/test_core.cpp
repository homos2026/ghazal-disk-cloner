#include "core/bitmap_runs.h"
#include "core/crc32.h"
#include "core/gzimg_format.h"
#include "core/partition_planner.h"

#include <cassert>
#include <cstring>
#include <iostream>
#include <vector>

using namespace ghazal;

static void test_crc32() {
    const char* s = "123456789";
    assert(crc32_compute(s, 9) == 0xCBF43926U);
}

static void test_bitmap_coalescing() {
    // 32 clusters of 4096 bytes each (4 bitmap bytes)
    // Cluster 0,1 used; cluster 2 free (4KB gap < 64KB -> merged!); cluster 3 used;
    // cluster 4..27 free (24*4KB = 96KB > 64KB -> separate run!); cluster 28,29 used
    uint8_t bm[4] = {0b00001011, 0x00, 0x00, 0b00110000};
    auto runs = build_extents_from_bitmap(bm, 32, 4096, 65536);
    assert(runs.size() == 2);
    assert(runs[0].offset_bytes == 0);
    assert(runs[0].length_bytes == 4ULL * 4096ULL);
    assert(runs[1].offset_bytes == 28ULL * 4096ULL);
    assert(runs[1].length_bytes == 2ULL * 4096ULL);

    auto chunks = chunk_extents({ExtentRun{0, 10ULL * 1024ULL * 1024ULL}}, kGzDefaultChunkBytes);
    assert(chunks.size() == 3);
    assert(chunks[0].length_bytes == kGzDefaultChunkBytes);
    assert(chunks[1].length_bytes == kGzDefaultChunkBytes);
    assert(chunks[2].length_bytes == 2ULL * 1024ULL * 1024ULL);
}

static void test_gzimg_roundtrip() {
    GzDiskMeta meta;
    meta.source_disk_bytes = 500ULL * 1024ULL * 1024ULL * 1024ULL;
    meta.sector_size = 512;
    meta.style = kPartStyleGpt;
    meta.mbr_signature = 0x12345678U;
    meta.disk_model = "Samsung NVMe 980 PRO";
    meta.os_description = "Windows 11 Xentry";
    meta.mbr_and_gpt_header_blob = {1, 2, 3, 4, 5};

    GzPartitionMeta efi;
    efi.index = 0;
    efi.offset_bytes = 1048576ULL;
    efi.size_bytes = 100ULL * 1048576ULL;
    efi.used_bytes = 35ULL * 1048576ULL;
    efi.role = kRoleEfi;
    efi.fs_type = "FAT32";
    efi.label = "SYSTEM";

    GzPartitionMeta os;
    os.index = 1;
    os.offset_bytes = 117ULL * 1048576ULL;
    os.size_bytes = 250ULL * 1024ULL * 1048576ULL;
    os.used_bytes = 95ULL * 1024ULL * 1048576ULL;
    os.role = kRoleWindowsOs;
    os.fs_type = "NTFS";
    os.label = "Windows";
    os.letter = "C";
    os.used_bitmap_mode = true;

    meta.partitions = {efi, os};

    auto blob = serialize_disk_meta(meta);
    GzDiskMeta decoded;
    assert(deserialize_disk_meta(blob.data(), blob.size(), decoded));
    assert(decoded.disk_model == meta.disk_model);
    assert(decoded.partitions.size() == 2);
    assert(decoded.partitions[1].role == kRoleWindowsOs);
    assert(decoded.partitions[1].used_bitmap_mode);

    std::vector<GzChunkIndexEntry> idx = {
        {0, 0, 128, 0, 4096, 2000},
        {1, 0, 2184, 4096, 4096, 1500},
    };
    auto iblob = serialize_chunk_index(idx);
    std::vector<GzChunkIndexEntry> idx2;
    assert(deserialize_chunk_index(iblob.data(), iblob.size(), 2, idx2));
    assert(idx2.size() == 2 && idx2[1].stored_size == 1500);
}

static void test_partition_planner_uefi_and_legacy() {
    constexpr uint64_t GiB = 1024ULL * 1024ULL * 1024ULL;
    constexpr uint64_t MiB = 1024ULL * 1024ULL;

    // 1) UEFI GPT 256 GiB -> 1 TiB expand
    GzDiskMeta uefi;
    uefi.style = kPartStyleGpt;
    uefi.source_disk_bytes = 256ULL * GiB;
    uefi.partitions = {
        {0, 1 * MiB, 100 * MiB, 30 * MiB, 512, 0, false, {}, {}, 0, kRoleEfi, "FAT32", "EFI", "", false, 0, {}},
        {1, 101 * MiB, 16 * MiB, 16 * MiB, 512, 0, false, {}, {}, 0, kRoleMsr, "RAW", "MSR", "", false, 0, {}},
        {2, 117 * MiB, 250 * GiB, 80 * GiB, 512, 0, false, {}, {}, 0, kRoleWindowsOs, "NTFS", "OS", "C", true, 0, {}},
        {3, 117 * MiB + 250 * GiB, 600 * MiB, 450 * MiB, 512, 0, false, {}, {}, 0, kRoleRecovery, "NTFS", "WinRE", "", true, 0, {}},
    };
    auto big_plan = compute_target_layout(uefi, 1024ULL * GiB, 512, true);
    assert(big_plan.ok);
    assert(big_plan.partitions.size() == 4);
    assert(big_plan.partitions[0].target_size_bytes == 100 * MiB);
    assert(big_plan.partitions[2].needs_fs_extend);
    assert(big_plan.partitions[2].target_size_bytes > 900ULL * GiB);
    assert(big_plan.partitions[3].target_offset_bytes + big_plan.partitions[3].target_size_bytes <= 1024ULL * GiB);
    assert(big_plan.partitions[3].target_offset_bytes % MiB == 0);

    // 2) Legacy MBR 500 GiB (only 90 GiB used) -> 240 GiB SSD shrink
    GzDiskMeta mbr;
    mbr.style = kPartStyleMbr;
    mbr.source_disk_bytes = 500ULL * GiB;
    mbr.partitions = {
        {0, 1 * MiB, 500 * MiB, 350 * MiB, 512, 0x07, true, {}, {}, 0, kRoleSystemReserved, "NTFS", "System Reserved", "", true, 0, {}},
        {1, 501 * MiB, 498 * GiB, 90 * GiB, 512, 0x07, false, {}, {}, 0, kRoleWindowsOs, "NTFS", "Win7 Xentry", "C", true, 0, {}},
    };
    auto small_plan = compute_target_layout(mbr, 240ULL * GiB, 512, true);
    assert(small_plan.ok);
    assert(small_plan.partitions[1].needs_fs_shrink_warning);
    assert(small_plan.partitions[1].target_size_bytes > 200ULL * GiB);

    // 3) Target too small for used data -> fail cleanly
    auto fail_plan = compute_target_layout(mbr, 64ULL * GiB, 512, true);
    assert(!fail_plan.ok);
}

int main() {
    test_crc32();
    test_bitmap_coalescing();
    test_gzimg_roundtrip();
    test_partition_planner_uefi_and_legacy();
    std::cout << "[PASS] All ghazal-disk-cloner portable core unit tests passed.\n";
    return 0;
}
