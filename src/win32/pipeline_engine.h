#pragma once
#ifdef _WIN32
#include "core/gzimg_format.h"
#include "win32/disk_enum.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace ghazal {

struct BackupOptions {
    uint32_t source_disk_index = 0;
    std::wstring output_file;
    GzCompression compression = kCompressZstdFast;
    std::string password;              // Empty = unencrypted
    bool raw_sector_mode = false;      // False = smart used-clusters only (NTFS/FAT32)
    bool skip_bad_sectors = true;
    bool verify_after_backup = true;
    bool use_vss = true;
};

struct RestoreOptions {
    std::wstring input_file;
    uint32_t target_disk_index = 0;
    std::string password;
    bool auto_resize_os = true;
    bool repair_boot = true;
    bool regenerate_disk_ids = true;
};

struct CloneOptions {
    uint32_t source_disk_index = 0;
    uint32_t target_disk_index = 0;
    bool raw_sector_mode = false;
    bool skip_bad_sectors = true;
    bool auto_resize_os = true;
    bool repair_boot = true;
    bool regenerate_disk_ids = true;
    bool use_vss = true;
};

struct LiveProgress {
    uint64_t bytes_processed = 0;
    uint64_t bytes_total = 0;
    uint64_t compressed_bytes = 0;
    double speed_bps = 0.0;
    double eta_seconds = -1.0;
    uint64_t bad_sectors_skipped = 0;
    std::string stage;
};

using ProgressCallback = std::function<void(const LiveProgress&)>;
using PipelineLogCallback = std::function<void(const std::string&)>;

bool inspect_gzimg_file(
    const std::wstring& path,
    GzFileHeader& header_out,
    GzDiskMeta& meta_out,
    std::string& err_out);

bool verify_gzimg_file(
    const std::wstring& path,
    const std::string& password,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out);

bool backup_disk_to_gzimg(
    const BackupOptions& opts,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out);

bool restore_gzimg_to_disk(
    const RestoreOptions& opts,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out);

bool clone_disk_to_disk(
    const CloneOptions& opts,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out);

/// Mounts a .vhd / .vhdx virtual disk read-only and converts it into a compressed/encrypted .gzimg archive.
bool convert_vhd_to_gzimg(
    const std::wstring& vhd_path,
    BackupOptions opts,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out);

/// Mounts a .vhd / .vhdx virtual disk read-only and clones it directly onto a target SSD/HDD with boot repair.
bool clone_vhd_to_disk(
    const std::wstring& vhd_path,
    CloneOptions opts,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out);

}  // namespace ghazal
#endif
