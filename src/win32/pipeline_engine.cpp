#ifdef _WIN32
#include "win32/win_common.h"
#include "win32/pipeline_engine.h"
#include "core/bitmap_runs.h"
#include "core/crc32.h"
#include "core/partition_planner.h"
#include "win32/boot_fix.h"
#include "win32/crypto_cng.h"
#include "win32/vhd_mount.h"
#include "win32/vss_snapshot.h"

#include <winioctl.h>
#include <zstd.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace ghazal {
namespace {

constexpr uint32_t kPbkdf2Iters = 200000;

void emit_log(const PipelineLogCallback& cb, const std::string& s) {
    if (cb) cb(s);
}

void build_chunk_nonce(uint32_t part_idx, uint64_t seq, uint8_t out[12]) noexcept {
    for (int i = 0; i < 4; ++i) out[i] = static_cast<uint8_t>((part_idx >> (i * 8)) & 0xFFU);
    for (int i = 0; i < 8; ++i) out[4 + i] = static_cast<uint8_t>((seq >> (i * 8)) & 0xFFU);
}

bool read_exact_at(HANDLE h, uint64_t offset, void* dst, uint32_t len, uint32_t sector_sz,
                   bool skip_bad, uint64_t& bad_sectors_out) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;

    uint32_t total_read = 0;
    auto* p = static_cast<uint8_t*>(dst);
    while (total_read < len) {
        DWORD got = 0;
        if (ReadFile(h, p + total_read, len - total_read, &got, nullptr)) {
            if (got == 0) break;
            total_read += got;
        } else {
            if (!skip_bad) return false;
            // Fall back to per-sector read for damaged media recovery
            const uint32_t step = sector_sz >= 512 ? sector_sz : 512;
            uint32_t cur = total_read;
            while (cur < len) {
                uint32_t sub = std::min(step, len - cur);
                LARGE_INTEGER sli{};
                sli.QuadPart = static_cast<LONGLONG>(offset + cur);
                SetFilePointerEx(h, sli, nullptr, FILE_BEGIN);
                DWORD sgot = 0;
                if (!ReadFile(h, p + cur, sub, &sgot, nullptr) || sgot == 0) {
                    std::memset(p + cur, 0, sub);
                    ++bad_sectors_out;
                }
                cur += sub;
            }
            return true;
        }
    }
    return total_read == len;
}

bool write_exact_at(HANDLE h, uint64_t offset, const void* src, uint32_t len) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    const auto* p = static_cast<const uint8_t*>(src);
    uint32_t written_total = 0;
    while (written_total < len) {
        DWORD wrote = 0;
        if (!WriteFile(h, p + written_total, len - written_total, &wrote, nullptr) || wrote == 0) {
            return false;
        }
        written_total += wrote;
    }
    return true;
}

bool read_file_exact(HANDLE h, void* dst, uint32_t len) {
    auto* p = static_cast<uint8_t*>(dst);
    uint32_t got_total = 0;
    while (got_total < len) {
        DWORD got = 0;
        if (!ReadFile(h, p + got_total, len - got_total, &got, nullptr) || got == 0) return false;
        got_total += got;
    }
    return true;
}

bool write_file_exact(HANDLE h, const void* src, uint32_t len) {
    const auto* p = static_cast<const uint8_t*>(src);
    uint32_t wrote_total = 0;
    while (wrote_total < len) {
        DWORD wrote = 0;
        if (!WriteFile(h, p + wrote_total, len - wrote_total, &wrote, nullptr) || wrote == 0) return false;
        wrote_total += wrote;
    }
    return true;
}

uint64_t exclude_system_junk_from_bitmap(
    const std::wstring& dev_path,
    uint8_t* bitmap_bytes,
    uint64_t total_clusters,
    uint32_t cluster_size) {
    if (!bitmap_bytes || total_clusters == 0 || cluster_size == 0) return 0;

    std::wstring base = dev_path;
    while (!base.empty() && base.back() == L'\\') base.pop_back();

    const wchar_t* junk_rel_paths[] = {
        L"\\pagefile.sys",
        L"\\hiberfil.sys",
        L"\\swapfile.sys",
        L"\\DumpStack.log.tmp",
        L"\\DumpStack.log",
    };

    uint64_t excluded_clusters = 0;
    std::vector<uint8_t> rp_buf(64U * 1024U);

    for (const auto* rel : junk_rel_paths) {
        std::wstring full = base + rel;
        HANDLE hf = CreateFileW(
            full.c_str(),
            FILE_READ_ATTRIBUTES | SYNCHRONIZE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            nullptr);
        if (hf == INVALID_HANDLE_VALUE) continue;

        STARTING_VCN_INPUT_BUFFER vcn_in{};
        vcn_in.StartingVcn.QuadPart = 0;
        while (true) {
            DWORD returned = 0;
            BOOL ok = DeviceIoControl(
                hf,
                FSCTL_GET_RETRIEVAL_POINTERS,
                &vcn_in,
                sizeof(vcn_in),
                rp_buf.data(),
                static_cast<DWORD>(rp_buf.size()),
                &returned,
                nullptr);
            DWORD err = ok ? ERROR_SUCCESS : GetLastError();
            if (!ok && err != ERROR_MORE_DATA) break;

            const auto* rpb = reinterpret_cast<const RETRIEVAL_POINTERS_BUFFER*>(rp_buf.data());
            if (rpb->ExtentCount == 0) break;

            LONGLONG prev_vcn = rpb->StartingVcn.QuadPart;
            for (DWORD i = 0; i < rpb->ExtentCount; ++i) {
                const LONGLONG next_vcn = rpb->Extents[i].NextVcn.QuadPart;
                const LONGLONG lcn = rpb->Extents[i].Lcn.QuadPart;
                const LONGLONG count = next_vcn - prev_vcn;
                if (lcn >= 0 && count > 0) {
                    const uint64_t ustart = static_cast<uint64_t>(lcn);
                    const uint64_t uend = std::min<uint64_t>(total_clusters, ustart + static_cast<uint64_t>(count));
                    for (uint64_t c = ustart; c < uend; ++c) {
                        uint8_t& byte = bitmap_bytes[c >> 3U];
                        const uint8_t mask = static_cast<uint8_t>(1U << (c & 7U));
                        if ((byte & mask) != 0) {
                            byte &= static_cast<uint8_t>(~mask);
                            ++excluded_clusters;
                        }
                    }
                }
                prev_vcn = next_vcn;
            }
            if (ok) break;
            vcn_in.StartingVcn = rpb->Extents[rpb->ExtentCount - 1].NextVcn;
        }
        CloseHandle(hf);
    }

    return excluded_clusters * static_cast<uint64_t>(cluster_size);
}

bool query_volume_extents(
    const std::wstring& dev_path,
    uint64_t part_size_bytes,
    uint32_t chunk_size,
    std::vector<ExtentRun>& out_runs,
    bool& used_bitmap,
    uint64_t& excluded_bytes_out) {
    used_bitmap = false;
    excluded_bytes_out = 0;
    HANDLE hv = CreateFileW(dev_path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hv == INVALID_HANDLE_VALUE) return false;

    DWORD bytes_per_sector = 512, sectors_per_cluster = 8;
    // If path is a VSS device object or volume GUID, append slash for GetDiskFreeSpaceW
    std::wstring fs_path = dev_path;
    if (!fs_path.empty() && fs_path.back() != L'\\') fs_path.push_back(L'\\');

    DWORD spc = 0, bps = 0, free_cl = 0, tot_cl = 0;
    if (GetDiskFreeSpaceW(fs_path.c_str(), &spc, &bps, &free_cl, &tot_cl) && spc > 0 && bps > 0) {
        sectors_per_cluster = spc;
        bytes_per_sector = bps;
    }
    const uint32_t cluster_size = sectors_per_cluster * bytes_per_sector;

    const uint64_t est_clusters = (part_size_bytes + cluster_size - 1ULL) / cluster_size;
    const size_t bm_bytes_needed = static_cast<size_t>((est_clusters + 7ULL) / 8ULL) + 4096U;
    std::vector<uint8_t> out_buf(sizeof(VOLUME_BITMAP_BUFFER) + bm_bytes_needed);

    STARTING_LCN_INPUT_BUFFER start_lcn{};
    start_lcn.StartingLcn.QuadPart = 0;
    DWORD returned = 0;
    BOOL ok = DeviceIoControl(hv, FSCTL_GET_VOLUME_BITMAP,
                              &start_lcn, sizeof(start_lcn),
                              out_buf.data(), static_cast<DWORD>(out_buf.size()),
                              &returned, nullptr);
    CloseHandle(hv);

    if (!ok && GetLastError() != ERROR_MORE_DATA) {
        return false;
    }

    auto* vb = reinterpret_cast<VOLUME_BITMAP_BUFFER*>(out_buf.data());
    const uint64_t total_clusters = static_cast<uint64_t>(vb->BitmapSize.QuadPart);
    if (total_clusters == 0 || returned <= offsetof(VOLUME_BITMAP_BUFFER, Buffer)) {
        return false;
    }

    excluded_bytes_out = exclude_system_junk_from_bitmap(dev_path, vb->Buffer, total_clusters, cluster_size);
    // Keep gap merge tight (16 KB) so SSDs never read gigabytes of empty fragmented space
    auto coalesced = build_extents_from_bitmap(vb->Buffer, total_clusters, cluster_size, 16384ULL);
    out_runs = chunk_extents(coalesced, chunk_size);
    used_bitmap = !out_runs.empty();
    return used_bitmap;
}

struct PartReadPlan {
    GzPartitionMeta meta;
    std::wstring source_device;  // Either VSS device, Volume GUID, or PhysicalDrive
    uint64_t read_base_offset = 0;  // 0 if volume/VSS handle, else partition.offset_bytes
    std::vector<ExtentRun> chunks;
};

bool prepare_source_read_plans(
    const WinDiskInfo& src_disk,
    bool raw_sector_mode,
    bool use_vss,
    uint32_t chunk_size,
    VssSnapshotSet& vss_out,
    GzDiskMeta& meta_out,
    std::vector<PartReadPlan>& plans_out,
    const PipelineLogCallback& log_cb,
    std::string& err_out) {
    if (!build_gz_disk_meta(src_disk, meta_out)) {
        err_out = "Failed to inspect source disk layout.";
        return false;
    }

    // Collect mounted NTFS/FAT32 volumes eligible for live VSS snapshot.
    std::vector<std::wstring> vss_volumes;
    if (use_vss && !raw_sector_mode) {
        for (const auto& p : src_disk.partitions) {
            if (!p.volume_guid.empty() &&
                (p.fs_type == "NTFS" || p.fs_type == "ReFS") &&
                p.role != kRoleEfi && p.role != kRoleMsr) {
                vss_volumes.push_back(p.volume_guid + L"\\");
            }
        }
    }

    if (!vss_volumes.empty()) {
        std::string vss_err;
        emit_log(log_cb, "Creating crash-consistent VSS Shadow Copy snapshot...");
        if (vss_out.create(vss_volumes, vss_err)) {
            emit_log(log_cb, "VSS Snapshot active (" + std::to_string(vss_volumes.size()) + " volume(s)).");
        } else {
            emit_log(log_cb, "VSS note: " + vss_err + " Falling back to direct volume read.");
        }
    }

    const std::wstring phys_path = L"\\\\.\\PhysicalDrive" + std::to_wstring(src_disk.disk_index);
    plans_out.clear();

    for (size_t i = 0; i < src_disk.partitions.size(); ++i) {
        const auto& wp = src_disk.partitions[i];
        auto& gm = meta_out.partitions[i];

        PartReadPlan rp;
        rp.meta = gm;

        if (gm.role == kRoleMsr) {
            // MSR is unformatted 16MB/128MB metadata partition: copy raw
            rp.source_device = phys_path;
            rp.read_base_offset = wp.offset_bytes;
            rp.chunks = build_raw_extents(wp.size_bytes, chunk_size);
        } else if (!raw_sector_mode && !wp.volume_guid.empty()) {
            std::wstring snap_dev = vss_out.snapshot_device_for(wp.volume_guid + L"\\");
            std::wstring vol_dev = snap_dev.empty() ? wp.volume_guid : snap_dev;
            bool used_bm = false;
            uint64_t excl_bytes = 0;
            if (query_volume_extents(vol_dev, wp.size_bytes, chunk_size, rp.chunks, used_bm, excl_bytes)) {
                rp.source_device = vol_dev;
                rp.read_base_offset = 0;
                gm.used_bitmap_mode = true;
                if (excl_bytes > 0) {
                    emit_log(log_cb, "Partition " + std::to_string(i + 1) +
                                         ": excluded " + format_bytes(excl_bytes) +
                                         " (pagefile/hiberfil/swapfile).");
                }
            } else {
                rp.source_device = snap_dev.empty() ? phys_path : snap_dev;
                rp.read_base_offset = snap_dev.empty() ? wp.offset_bytes : 0;
                rp.chunks = build_raw_extents(wp.size_bytes, chunk_size);
            }
        } else {
            rp.source_device = phys_path;
            rp.read_base_offset = wp.offset_bytes;
            rp.chunks = build_raw_extents(wp.size_bytes, chunk_size);
        }

        uint64_t total_pay = 0;
        for (const auto& c : rp.chunks) total_pay += c.length_bytes;
        gm.payload_uncompressed_bytes = total_pay;
        rp.meta = gm;
        plans_out.push_back(std::move(rp));
    }

    return true;
}

}  // namespace

bool inspect_gzimg_file(
    const std::wstring& path,
    GzFileHeader& header_out,
    GzDiskMeta& meta_out,
    std::string& err_out) {
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        err_out = "Cannot open image file: " + win32_error_text(GetLastError());
        return false;
    }

    if (!read_file_exact(hf, &header_out, sizeof(header_out))) {
        CloseHandle(hf);
        err_out = "Failed to read GZIMG header.";
        return false;
    }
    if (std::memcmp(header_out.magic, kGzMagic, 8) != 0 || header_out.version != kGzFormatVersion) {
        CloseHandle(hf);
        err_out = "Invalid or unsupported .gzimg file format.";
        return false;
    }

    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(header_out.metadata_offset);
    if (!SetFilePointerEx(hf, li, nullptr, FILE_BEGIN) || header_out.metadata_size > 16ULL * 1024ULL * 1024ULL) {
        CloseHandle(hf);
        err_out = "Corrupt metadata pointer in .gzimg file.";
        return false;
    }
    std::vector<uint8_t> mblob(static_cast<size_t>(header_out.metadata_size));
    bool ok = read_file_exact(hf, mblob.data(), static_cast<uint32_t>(mblob.size()));
    CloseHandle(hf);
    if (!ok || !deserialize_disk_meta(mblob.data(), mblob.size(), meta_out)) {
        err_out = "Failed to parse disk metadata from .gzimg file.";
        return false;
    }
    return true;
}

bool backup_disk_to_gzimg(
    const BackupOptions& opts,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out) {
    enable_backup_privileges();

    std::vector<WinDiskInfo> disks;
    enumerate_physical_disks(disks);
    const WinDiskInfo* src_disk = nullptr;
    for (const auto& d : disks) {
        if (d.disk_index == opts.source_disk_index) { src_disk = &d; break; }
    }
    if (!src_disk) {
        err_out = "Source Disk " + std::to_string(opts.source_disk_index) + " not found.";
        return false;
    }

    // Create/truncate output file BEFORE creating VSS snapshot so overwriting an old
    // .gzimg on the source drive never drags the old backup into the VSS snapshot!
    HANDLE hout = CreateFileW(opts.output_file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hout == INVALID_HANDLE_VALUE) {
        err_out = "Cannot create output .gzimg file: " + win32_error_text(GetLastError());
        return false;
    }

    VssSnapshotSet vss;
    GzDiskMeta disk_meta;
    std::vector<PartReadPlan> plans;
    const uint32_t chunk_sz = kGzDefaultChunkBytes;

    if (!prepare_source_read_plans(*src_disk, opts.raw_sector_mode, opts.use_vss,
                                   chunk_sz, vss, disk_meta, plans, log_cb, err_out)) {
        CloseHandle(hout);
        DeleteFileW(opts.output_file.c_str());
        return false;
    }

    uint64_t total_payload_bytes = 0;
    for (const auto& rp : plans) {
        for (const auto& c : rp.chunks) total_payload_bytes += c.length_bytes;
    }

    GzFileHeader hdr{};
    std::memcpy(hdr.magic, kGzMagic, 8);
    hdr.version = kGzFormatVersion;
    hdr.compression = opts.compression;
    hdr.chunk_size = chunk_sz;
    hdr.sector_size = disk_meta.sector_size;
    hdr.partition_style = disk_meta.style;
    hdr.source_disk_bytes = disk_meta.source_disk_bytes;
    hdr.created_unix_utc = static_cast<uint64_t>(std::time(nullptr));
    if (disk_meta.style == kPartStyleGpt) hdr.flags |= kFlagUefiGpt;
    if (opts.raw_sector_mode) hdr.flags |= kFlagRawSectorMode;

    const bool encrypted = !opts.password.empty();
    std::array<uint8_t, 32> enc_key{};
    if (encrypted) {
        hdr.flags |= kFlagEncrypted;
        hdr.kdf_iterations = kPbkdf2Iters;
        if (!random_bytes(hdr.salt, sizeof(hdr.salt)) ||
            !derive_key_pbkdf2(opts.password, hdr.salt, sizeof(hdr.salt), hdr.kdf_iterations, enc_key)) {
            CloseHandle(hout);
            DeleteFileW(opts.output_file.c_str());
            err_out = "CNG PBKDF2 key derivation failed.";
            return false;
        }
    }

    if (!write_file_exact(hout, &hdr, sizeof(hdr))) {
        CloseHandle(hout);
        err_out = "Failed writing initial GZIMG header.";
        return false;
    }

    struct RawJob {
        uint64_t seq = 0;
        uint32_t part_idx = 0;
        uint64_t rel_offset = 0;
        std::shared_ptr<const std::vector<uint8_t>> raw;
    };
    struct HashJob {
        uint32_t part_idx = 0;
        std::shared_ptr<const std::vector<uint8_t>> raw;
    };
    struct EncodedJob {
        uint64_t seq = 0;
        uint32_t part_idx = 0;
        uint64_t rel_offset = 0;
        uint32_t raw_size = 0;
        uint32_t crc32 = 0;
        uint32_t flags = 0;
        uint8_t nonce[12]{};
        uint8_t tag[16]{};
        std::vector<uint8_t> payload;
    };

    const int zstd_lvl = zstd_level_for(opts.compression);
    const unsigned hw = std::thread::hardware_concurrency();
    const size_t num_workers = std::clamp<size_t>(hw ? hw : 4, 2, 16);

    std::mutex read_mtx, hash_mtx, write_mtx;
    std::condition_variable cv_read_not_empty, cv_read_not_full, cv_hash_ready, cv_hash_not_full, cv_write_ready;
    std::deque<RawJob> read_queue;
    std::deque<HashJob> hash_queue;
    std::map<uint64_t, EncodedJob> encoded_map;
    bool all_read_done = false;
    bool all_hash_done = false;
    bool all_workers_done = false;
    std::atomic<bool> io_failed{false};
    std::atomic<uint64_t> bad_sectors{0};
    std::string worker_err;

    std::vector<Sha256Hasher> part_hashers(plans.size());
    std::vector<GzChunkIndexEntry> chunk_index;
    uint64_t current_file_offset = sizeof(hdr);
    uint64_t bytes_done = 0;
    uint64_t bytes_written_comp = 0;

    emit_log(log_cb, "Starting parallel Zstd L" + std::to_string(zstd_lvl) + " (" +
                         std::to_string(num_workers) + " workers) backup: " +
                         format_bytes(total_payload_bytes) + " allocated data...");

    const auto start_tp = std::chrono::steady_clock::now();

    // Dedicated SHA-256 thread so disk Reader never waits for CPU hashing
    std::thread hasher_thr([&]() {
        while (true) {
            HashJob hj;
            {
                std::unique_lock<std::mutex> lk(hash_mtx);
                cv_hash_ready.wait(lk, [&]() {
                    return !hash_queue.empty() || all_hash_done || cancel_flag.load() || io_failed.load();
                });
                if (cancel_flag.load() || io_failed.load() || (hash_queue.empty() && all_hash_done)) break;
                hj = std::move(hash_queue.front());
                hash_queue.pop_front();
                cv_hash_not_full.notify_one();
            }
            if (hj.part_idx < part_hashers.size() && hj.raw) {
                part_hashers[hj.part_idx].update(hj.raw->data(), hj.raw->size());
            }
        }
    });

    // Writer thread preserves exact sequence
    std::thread writer([&]() {
        uint64_t next_seq = 0;
        while (true) {
            EncodedJob ej;
            {
                std::unique_lock<std::mutex> lk(write_mtx);
                cv_write_ready.wait(lk, [&]() {
                    return encoded_map.count(next_seq) > 0 ||
                           (all_workers_done && encoded_map.empty()) ||
                           cancel_flag.load() || io_failed.load();
                });
                if (cancel_flag.load() || io_failed.load()) break;
                auto it = encoded_map.find(next_seq);
                if (it == encoded_map.end()) {
                    if (all_workers_done) break;
                    continue;
                }
                ej = std::move(it->second);
                encoded_map.erase(it);
            }

            GzChunkHeader ch{};
            ch.partition_index = ej.part_idx;
            ch.flags = ej.flags;
            ch.rel_offset_bytes = ej.rel_offset;
            ch.raw_size = ej.raw_size;
            ch.stored_size = static_cast<uint32_t>(ej.payload.size());
            ch.crc32 = ej.crc32;
            std::memcpy(ch.nonce, ej.nonce, 12);
            std::memcpy(ch.tag, ej.tag, 16);

            if (!write_file_exact(hout, &ch, sizeof(ch)) ||
                (!ej.payload.empty() && !write_file_exact(hout, ej.payload.data(), ch.stored_size))) {
                std::lock_guard<std::mutex> lk(write_mtx);
                worker_err = "Write failure to .gzimg: " + win32_error_text(GetLastError());
                io_failed.store(true);
                cv_read_not_full.notify_all();
                cv_hash_not_full.notify_all();
                cv_read_not_empty.notify_all();
                cv_hash_ready.notify_all();
                break;
            }

            GzChunkIndexEntry ie{};
            ie.partition_index = ej.part_idx;
            ie.file_offset = current_file_offset;
            ie.rel_offset_bytes = ej.rel_offset;
            ie.raw_size = ej.raw_size;
            ie.stored_size = ch.stored_size;
            chunk_index.push_back(ie);

            current_file_offset += sizeof(ch) + ch.stored_size;
            bytes_written_comp += ch.stored_size;
            bytes_done += ej.raw_size;

            if (progress_cb) {
                double elapsed = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - start_tp).count();
                double spd = elapsed > 0.05 ? static_cast<double>(bytes_done) / elapsed : 0.0;
                double eta = (spd > 1.0 && total_payload_bytes >= bytes_done)
                                 ? static_cast<double>(total_payload_bytes - bytes_done) / spd
                                 : -1.0;
                LiveProgress lp;
                lp.bytes_processed = bytes_done;
                lp.bytes_total = total_payload_bytes;
                lp.compressed_bytes = bytes_written_comp;
                lp.speed_bps = spd;
                lp.eta_seconds = eta;
                lp.bad_sectors_skipped = bad_sectors.load();
                lp.stage = "Imaging Disk (Partition " + std::to_string(ej.part_idx + 1) + ")";
                progress_cb(lp);
            }
            ++next_seq;
        }
    });

    // Workers pool
    std::atomic<size_t> active_workers{num_workers};
    std::vector<std::thread> workers;
    workers.reserve(num_workers);
    for (size_t w = 0; w < num_workers; ++w) {
        workers.emplace_back([&]() {
            ZSTD_CCtx* cctx = ZSTD_createCCtx();
            AesGcmKey aes;
            if (encrypted) aes.init(enc_key);

            while (true) {
                RawJob job;
                {
                    std::unique_lock<std::mutex> lk(read_mtx);
                    cv_read_not_empty.wait(lk, [&]() {
                        return !read_queue.empty() || all_read_done || cancel_flag.load() || io_failed.load();
                    });
                    if (cancel_flag.load() || io_failed.load() || (read_queue.empty() && all_read_done)) break;
                    job = std::move(read_queue.front());
                    read_queue.pop_front();
                    cv_read_not_full.notify_one();
                }

                const auto& raw_vec = *job.raw;
                EncodedJob ej;
                ej.seq = job.seq;
                ej.part_idx = job.part_idx;
                ej.rel_offset = job.rel_offset;
                ej.raw_size = static_cast<uint32_t>(raw_vec.size());
                ej.crc32 = crc32_compute(raw_vec.data(), raw_vec.size());

                // Fast 64-bit word scan for all-zero chunk detection
                bool all_zero = true;
                {
                    const size_t n8 = raw_vec.size() / 8;
                    const auto* w64 = reinterpret_cast<const uint64_t*>(raw_vec.data());
                    for (size_t k = 0; k < n8; ++k) {
                        if (w64[k] != 0) { all_zero = false; break; }
                    }
                    if (all_zero) {
                        for (size_t k = n8 * 8; k < raw_vec.size(); ++k) {
                            if (raw_vec[k] != 0) { all_zero = false; break; }
                        }
                    }
                }
                if (all_zero) {
                    ej.flags |= kChunkZeroFill;
                } else {
                    std::vector<uint8_t> comp;
                    if (zstd_lvl != 0 && cctx) {
                        size_t bound = ZSTD_compressBound(raw_vec.size());
                        comp.resize(bound);
                        size_t csz = ZSTD_compressCCtx(cctx, comp.data(), bound,
                                                       raw_vec.data(), raw_vec.size(), zstd_lvl);
                        if (!ZSTD_isError(csz) && csz < raw_vec.size()) {
                            comp.resize(csz);
                            ej.flags |= kChunkCompressed;
                        } else {
                            comp = raw_vec;
                        }
                    } else {
                        comp = raw_vec;
                    }

                    if (encrypted) {
                        build_chunk_nonce(ej.part_idx, ej.seq, ej.nonce);
                        std::vector<uint8_t> cipher;
                        if (!aes.encrypt(ej.nonce, comp.data(), comp.size(), cipher, ej.tag)) {
                            std::lock_guard<std::mutex> lk(write_mtx);
                            worker_err = "AES-256-GCM encryption failed.";
                            io_failed.store(true);
                            cv_write_ready.notify_all();
                            break;
                        }
                        ej.flags |= kChunkEncrypted;
                        ej.payload = std::move(cipher);
                    } else {
                        ej.payload = std::move(comp);
                    }
                }

                {
                    std::lock_guard<std::mutex> lk(write_mtx);
                    encoded_map.emplace(ej.seq, std::move(ej));
                    cv_write_ready.notify_one();
                }
            }

            if (cctx) ZSTD_freeCCtx(cctx);
            if (active_workers.fetch_sub(1) == 1) {
                std::lock_guard<std::mutex> lk(write_mtx);
                all_workers_done = true;
                cv_write_ready.notify_all();
            }
        });
    }

    // Reader (runs on calling thread)
    uint64_t seq = 0;
    for (size_t pi = 0; pi < plans.size() && !cancel_flag.load() && !io_failed.load(); ++pi) {
        const auto& rp = plans[pi];
        HANDLE hsrc = CreateFileW(rp.source_device.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hsrc == INVALID_HANDLE_VALUE) {
            err_out = "Cannot read source partition/disk: " + win32_error_text(GetLastError());
            io_failed.store(true);
            break;
        }
        DWORD ret_dasd = 0;
        DeviceIoControl(hsrc, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0, nullptr, 0, &ret_dasd, nullptr);

        for (const auto& ex : rp.chunks) {
            if (cancel_flag.load() || io_failed.load()) break;

            auto buf = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(ex.length_bytes));
            uint64_t bad_cnt = 0;
            if (!read_exact_at(hsrc, rp.read_base_offset + ex.offset_bytes,
                               buf->data(), static_cast<uint32_t>(ex.length_bytes),
                               disk_meta.sector_size, opts.skip_bad_sectors, bad_cnt)) {
                err_out = "Disk read error at offset " + std::to_string(ex.offset_bytes) +
                          ": " + win32_error_text(GetLastError());
                io_failed.store(true);
                break;
            }
            if (bad_cnt > 0) bad_sectors.fetch_add(bad_cnt);

            {
                std::unique_lock<std::mutex> lk(hash_mtx);
                cv_hash_not_full.wait(lk, [&]() {
                    return hash_queue.size() < 24 || cancel_flag.load() || io_failed.load();
                });
                if (cancel_flag.load() || io_failed.load()) break;
                hash_queue.push_back(HashJob{static_cast<uint32_t>(pi), buf});
                cv_hash_ready.notify_one();
            }

            {
                std::unique_lock<std::mutex> lk(read_mtx);
                cv_read_not_full.wait(lk, [&]() {
                    return read_queue.size() < 24 || cancel_flag.load() || io_failed.load();
                });
                if (cancel_flag.load() || io_failed.load()) break;
                read_queue.push_back(RawJob{seq++, static_cast<uint32_t>(pi), ex.offset_bytes, std::move(buf)});
                cv_read_not_empty.notify_one();
            }
        }
        CloseHandle(hsrc);
    }

    {
        std::lock_guard<std::mutex> lk(read_mtx);
        all_read_done = true;
    }
    cv_read_not_empty.notify_all();
    {
        std::lock_guard<std::mutex> lk(hash_mtx);
        all_hash_done = true;
    }
    cv_hash_ready.notify_all();

    hasher_thr.join();
    for (size_t pi = 0; pi < plans.size(); ++pi) {
        disk_meta.partitions[pi].payload_sha256 = part_hashers[pi].finish();
    }
    for (auto& t : workers) t.join();
    {
        std::lock_guard<std::mutex> lk(write_mtx);
        cv_write_ready.notify_all();
    }
    writer.join();

    if (cancel_flag.load()) {
        CloseHandle(hout);
        DeleteFileW(opts.output_file.c_str());
        err_out = "Backup cancelled by user.";
        return false;
    }
    if (io_failed.load()) {
        CloseHandle(hout);
        DeleteFileW(opts.output_file.c_str());
        if (err_out.empty()) err_out = worker_err.empty() ? "Backup I/O failure." : worker_err;
        return false;
    }

    // Write Chunk Index & Disk Metadata at tail and patch FileHeader atomically
    auto idx_blob = serialize_chunk_index(chunk_index);
    auto meta_blob = serialize_disk_meta(disk_meta);

    hdr.index_offset = current_file_offset;
    hdr.index_count = static_cast<uint32_t>(chunk_index.size());
    if (!idx_blob.empty() && !write_file_exact(hout, idx_blob.data(), static_cast<uint32_t>(idx_blob.size()))) {
        CloseHandle(hout);
        err_out = "Failed writing chunk index.";
        return false;
    }
    hdr.metadata_offset = current_file_offset + idx_blob.size();
    hdr.metadata_size = meta_blob.size();
    if (!write_file_exact(hout, meta_blob.data(), static_cast<uint32_t>(meta_blob.size()))) {
        CloseHandle(hout);
        err_out = "Failed writing disk metadata.";
        return false;
    }

    {
        Sha256Hasher toc_h;
        if (!idx_blob.empty()) toc_h.update(idx_blob.data(), idx_blob.size());
        toc_h.update(meta_blob.data(), meta_blob.size());
        auto d = toc_h.finish();
        std::memcpy(hdr.toc_sha256, d.data(), 32);
    }

    FlushFileBuffers(hout);
    LARGE_INTEGER z{};
    SetFilePointerEx(hout, z, nullptr, FILE_BEGIN);
    write_file_exact(hout, &hdr, sizeof(hdr));
    FlushFileBuffers(hout);
    CloseHandle(hout);

    emit_log(log_cb, "Image saved (" + format_bytes(current_file_offset + idx_blob.size() + meta_blob.size()) +
                         " compressed from " + format_bytes(total_payload_bytes) + ").");

    if (opts.verify_after_backup) {
        emit_log(log_cb, "Verifying .gzimg integrity (CRC32 + Zstd + SHA-256)...");
        if (!verify_gzimg_file(opts.output_file, opts.password, cancel_flag, progress_cb, log_cb, err_out)) {
            return false;
        }
    }
    return true;
}

bool verify_gzimg_file(
    const std::wstring& path,
    const std::string& password,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out) {
    GzFileHeader hdr{};
    GzDiskMeta meta{};
    if (!inspect_gzimg_file(path, hdr, meta, err_out)) return false;

    const bool encrypted = (hdr.flags & kFlagEncrypted) != 0;
    std::array<uint8_t, 32> enc_key{};
    AesGcmKey aes;
    if (encrypted) {
        if (password.empty()) {
            err_out = "Image is encrypted; password is required.";
            return false;
        }
        if (!derive_key_pbkdf2(password, hdr.salt, sizeof(hdr.salt), hdr.kdf_iterations, enc_key) ||
            !aes.init(enc_key)) {
            err_out = "Failed deriving decryption key.";
            return false;
        }
    }

    HANDLE hin = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hin == INVALID_HANDLE_VALUE) {
        err_out = "Cannot open .gzimg for verify.";
        return false;
    }

    LARGE_INTEGER li{};
    li.QuadPart = sizeof(GzFileHeader);
    SetFilePointerEx(hin, li, nullptr, FILE_BEGIN);

    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    std::vector<Sha256Hasher> part_hashers(meta.partitions.size());
    uint64_t total_raw = 0;
    for (const auto& p : meta.partitions) total_raw += p.payload_uncompressed_bytes;
    uint64_t done = 0;
    const auto start_tp = std::chrono::steady_clock::now();

    for (uint32_t i = 0; i < hdr.index_count; ++i) {
        if (cancel_flag.load()) {
            ZSTD_freeDCtx(dctx);
            CloseHandle(hin);
            err_out = "Verify cancelled.";
            return false;
        }
        GzChunkHeader ch{};
        if (!read_file_exact(hin, &ch, sizeof(ch))) {
            ZSTD_freeDCtx(dctx);
            CloseHandle(hin);
            err_out = "Truncated chunk header at #" + std::to_string(i);
            return false;
        }
        std::vector<uint8_t> payload(ch.stored_size);
        if (ch.stored_size > 0 && !read_file_exact(hin, payload.data(), ch.stored_size)) {
            ZSTD_freeDCtx(dctx);
            CloseHandle(hin);
            err_out = "Truncated chunk payload at #" + std::to_string(i);
            return false;
        }

        std::vector<uint8_t> raw;
        if (ch.flags & kChunkZeroFill) {
            raw.assign(ch.raw_size, 0);
        } else {
            if (ch.flags & kChunkEncrypted) {
                std::vector<uint8_t> dec;
                if (!aes.decrypt(ch.nonce, ch.tag, payload.data(), payload.size(), dec)) {
                    ZSTD_freeDCtx(dctx);
                    CloseHandle(hin);
                    err_out = "Authentication failed (wrong password or corrupt chunk #" + std::to_string(i) + ").";
                    return false;
                }
                payload = std::move(dec);
            }
            if (ch.flags & kChunkCompressed) {
                raw.resize(ch.raw_size);
                size_t dsz = ZSTD_decompressDCtx(dctx, raw.data(), raw.size(), payload.data(), payload.size());
                if (ZSTD_isError(dsz) || dsz != ch.raw_size) {
                    ZSTD_freeDCtx(dctx);
                    CloseHandle(hin);
                    err_out = "Zstd decompression failure at chunk #" + std::to_string(i);
                    return false;
                }
            } else {
                raw = std::move(payload);
            }
        }

        if (crc32_compute(raw.data(), raw.size()) != ch.crc32) {
            ZSTD_freeDCtx(dctx);
            CloseHandle(hin);
            err_out = "CRC32 checksum mismatch at chunk #" + std::to_string(i);
            return false;
        }
        if (ch.partition_index < part_hashers.size()) {
            part_hashers[ch.partition_index].update(raw.data(), raw.size());
        }
        done += ch.raw_size;
        if (progress_cb && (i % 16 == 0 || i + 1 == hdr.index_count)) {
            double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_tp).count();
            LiveProgress lp;
            lp.bytes_processed = done;
            lp.bytes_total = total_raw;
            lp.speed_bps = el > 0.05 ? static_cast<double>(done) / el : 0.0;
            lp.stage = "Verifying Image Checksums";
            progress_cb(lp);
        }
    }

    ZSTD_freeDCtx(dctx);
    CloseHandle(hin);

    for (size_t pi = 0; pi < meta.partitions.size(); ++pi) {
        if (meta.partitions[pi].payload_uncompressed_bytes == 0) continue;
        auto got = part_hashers[pi].finish();
        if (got != meta.partitions[pi].payload_sha256) {
            err_out = "Partition #" + std::to_string(pi + 1) + " SHA-256 verification failed!";
            return false;
        }
    }

    emit_log(log_cb, "Verification PASSED: All CRC32, Zstd streams, and SHA-256 digests match 100%.");
    return true;
}

bool restore_gzimg_to_disk(
    const RestoreOptions& opts,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out) {
    enable_backup_privileges();

    GzFileHeader hdr{};
    GzDiskMeta meta{};
    if (!inspect_gzimg_file(opts.input_file, hdr, meta, err_out)) return false;

    std::vector<WinDiskInfo> disks;
    enumerate_physical_disks(disks);
    const WinDiskInfo* target = nullptr;
    for (const auto& d : disks) {
        if (d.disk_index == opts.target_disk_index) { target = &d; break; }
    }
    if (!target) {
        err_out = "Target Disk " + std::to_string(opts.target_disk_index) + " not found.";
        return false;
    }
    if (target->is_boot_os_disk && !is_running_in_winpe()) {
        err_out = "Cannot overwrite the live running Windows OS disk from inside Windows! Boot from Rescue USB instead.";
        return false;
    }

    auto plan = compute_target_layout(meta, target->size_bytes, target->sector_size, opts.auto_resize_os);
    if (!plan.ok) {
        err_out = plan.error;
        return false;
    }

    const bool encrypted = (hdr.flags & kFlagEncrypted) != 0;
    std::array<uint8_t, 32> enc_key{};
    AesGcmKey aes;
    if (encrypted) {
        if (opts.password.empty()) {
            err_out = "Image is encrypted; enter the password.";
            return false;
        }
        if (!derive_key_pbkdf2(opts.password, hdr.salt, sizeof(hdr.salt), hdr.kdf_iterations, enc_key) ||
            !aes.init(enc_key)) {
            err_out = "Failed deriving decryption key.";
            return false;
        }
    }

    // Read chunk index first BEFORE erasing target disk so shrink-extent bounds are checked safely!
    HANDLE hin = CreateFileW(opts.input_file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hin == INVALID_HANDLE_VALUE) {
        err_out = "Cannot open input .gzimg: " + win32_error_text(GetLastError());
        return false;
    }
    std::vector<GzChunkIndexEntry> index_entries;
    if (hdr.index_count > 0) {
        LARGE_INTEGER idx_li{};
        idx_li.QuadPart = static_cast<LONGLONG>(hdr.index_offset);
        SetFilePointerEx(hin, idx_li, nullptr, FILE_BEGIN);
        std::vector<uint8_t> idx_raw(static_cast<size_t>(hdr.index_count) * sizeof(GzChunkIndexEntry));
        if (!read_file_exact(hin, idx_raw.data(), static_cast<uint32_t>(idx_raw.size())) ||
            !deserialize_chunk_index(idx_raw.data(), idx_raw.size(), hdr.index_count, index_entries)) {
            CloseHandle(hin);
            err_out = "Failed reading chunk index table.";
            return false;
        }
        for (const auto& ie : index_entries) {
            if (ie.partition_index < plan.partitions.size()) {
                const uint64_t end_off = ie.rel_offset_bytes + ie.raw_size;
                if (end_off > plan.partitions[ie.partition_index].target_size_bytes) {
                    CloseHandle(hin);
                    err_out = "Source partition contains data beyond target SSD shrink boundary (" +
                              format_bytes(end_off) + " > " +
                              format_bytes(plan.partitions[ie.partition_index].target_size_bytes) +
                              "). Shrink source partition in Windows before imaging onto a smaller SSD.";
                    return false;
                }
            }
        }
    }

    // Now partition target disk
    if (!initialize_and_partition_target_disk(opts.target_disk_index, plan, opts.regenerate_disk_ids, log_cb, err_out)) {
        CloseHandle(hin);
        return false;
    }

    std::wstring target_path = L"\\\\.\\PhysicalDrive" + std::to_wstring(opts.target_disk_index);
    HANDLE hdst = CreateFileW(target_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (hdst == INVALID_HANDLE_VALUE) {
        CloseHandle(hin);
        err_out = "Cannot open target disk for writing: " + win32_error_text(GetLastError());
        return false;
    }
    DWORD ret_dasd = 0;
    DeviceIoControl(hdst, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0, nullptr, 0, &ret_dasd, nullptr);

    LARGE_INTEGER start_li{};
    start_li.QuadPart = sizeof(GzFileHeader);
    SetFilePointerEx(hin, start_li, nullptr, FILE_BEGIN);

    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    uint64_t total_raw = 0;
    for (const auto& p : meta.partitions) total_raw += p.payload_uncompressed_bytes;
    uint64_t written_done = 0;
    const auto start_tp = std::chrono::steady_clock::now();

    std::vector<uint8_t> zeros(hdr.chunk_size, 0);

    for (uint32_t i = 0; i < hdr.index_count; ++i) {
        if (cancel_flag.load()) {
            ZSTD_freeDCtx(dctx);
            CloseHandle(hdst);
            CloseHandle(hin);
            err_out = "Restore cancelled.";
            return false;
        }
        GzChunkHeader ch{};
        if (!read_file_exact(hin, &ch, sizeof(ch))) {
            ZSTD_freeDCtx(dctx);
            CloseHandle(hdst);
            CloseHandle(hin);
            err_out = "Truncated chunk header during restore.";
            return false;
        }
        std::vector<uint8_t> payload(ch.stored_size);
        if (ch.stored_size > 0 && !read_file_exact(hin, payload.data(), ch.stored_size)) {
            ZSTD_freeDCtx(dctx);
            CloseHandle(hdst);
            CloseHandle(hin);
            err_out = "Truncated chunk payload during restore.";
            return false;
        }

        if (ch.partition_index >= plan.partitions.size()) continue;
        const uint64_t target_abs = plan.partitions[ch.partition_index].target_offset_bytes + ch.rel_offset_bytes;

        if (ch.flags & kChunkZeroFill) {
            if (!write_exact_at(hdst, target_abs, zeros.data(), ch.raw_size)) {
                ZSTD_freeDCtx(dctx);
                CloseHandle(hdst);
                CloseHandle(hin);
                err_out = "Disk write failed: " + win32_error_text(GetLastError());
                return false;
            }
        } else {
            if (ch.flags & kChunkEncrypted) {
                std::vector<uint8_t> dec;
                if (!aes.decrypt(ch.nonce, ch.tag, payload.data(), payload.size(), dec)) {
                    ZSTD_freeDCtx(dctx);
                    CloseHandle(hdst);
                    CloseHandle(hin);
                    err_out = "Wrong password or corrupted image chunk #" + std::to_string(i);
                    return false;
                }
                payload = std::move(dec);
            }
            std::vector<uint8_t> raw;
            if (ch.flags & kChunkCompressed) {
                raw.resize(ch.raw_size);
                size_t dsz = ZSTD_decompressDCtx(dctx, raw.data(), raw.size(), payload.data(), payload.size());
                if (ZSTD_isError(dsz) || dsz != ch.raw_size) {
                    ZSTD_freeDCtx(dctx);
                    CloseHandle(hdst);
                    CloseHandle(hin);
                    err_out = "Zstd decompression error during restore.";
                    return false;
                }
            } else {
                raw = std::move(payload);
            }

            if (crc32_compute(raw.data(), raw.size()) != ch.crc32) {
                ZSTD_freeDCtx(dctx);
                CloseHandle(hdst);
                CloseHandle(hin);
                err_out = "CRC32 mismatch during restore at chunk #" + std::to_string(i);
                return false;
            }

            if (!write_exact_at(hdst, target_abs, raw.data(), ch.raw_size)) {
                ZSTD_freeDCtx(dctx);
                CloseHandle(hdst);
                CloseHandle(hin);
                err_out = "Target disk write error at offset " + std::to_string(target_abs) +
                          ": " + win32_error_text(GetLastError());
                return false;
            }
        }

        written_done += ch.raw_size;
        if (progress_cb && (i % 8 == 0 || i + 1 == hdr.index_count)) {
            double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_tp).count();
            double spd = el > 0.05 ? static_cast<double>(written_done) / el : 0.0;
            double eta = (spd > 1.0 && total_raw >= written_done)
                             ? static_cast<double>(total_raw - written_done) / spd : -1.0;
            LiveProgress lp;
            lp.bytes_processed = written_done;
            lp.bytes_total = total_raw;
            lp.speed_bps = spd;
            lp.eta_seconds = eta;
            lp.stage = "Restoring Partition " + std::to_string(ch.partition_index + 1);
            progress_cb(lp);
        }
    }

    FlushFileBuffers(hdst);
    ZSTD_freeDCtx(dctx);
    CloseHandle(hdst);
    CloseHandle(hin);

    if (opts.repair_boot) {
        if (!repair_target_boot_and_extend_fs(opts.target_disk_index, plan, log_cb, err_out)) {
            return false;
        }
    }

    emit_log(log_cb, "Restore completed successfully!");
    return true;
}

bool clone_disk_to_disk(
    const CloneOptions& opts,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out) {
    enable_backup_privileges();
    if (opts.source_disk_index == opts.target_disk_index) {
        err_out = "Source and Target disk cannot be the same.";
        return false;
    }

    std::vector<WinDiskInfo> disks;
    enumerate_physical_disks(disks);
    const WinDiskInfo* src = nullptr;
    const WinDiskInfo* dst = nullptr;
    for (const auto& d : disks) {
        if (d.disk_index == opts.source_disk_index) src = &d;
        if (d.disk_index == opts.target_disk_index) dst = &d;
    }
    if (!src || !dst) {
        err_out = "Selected source or target disk was not found.";
        return false;
    }
    if (dst->is_boot_os_disk && !is_running_in_winpe()) {
        err_out = "Cannot overwrite the live running Windows OS disk!";
        return false;
    }

    VssSnapshotSet vss;
    GzDiskMeta src_meta;
    std::vector<PartReadPlan> plans;
    const uint32_t chunk_sz = kGzDefaultChunkBytes;
    if (!prepare_source_read_plans(*src, opts.raw_sector_mode, opts.use_vss,
                                   chunk_sz, vss, src_meta, plans, log_cb, err_out)) {
        return false;
    }

    auto plan = compute_target_layout(src_meta, dst->size_bytes, dst->sector_size, opts.auto_resize_os);
    if (!plan.ok) {
        err_out = plan.error;
        return false;
    }

    // Safety pre-check: ensure no used extent exceeds shrunk partition boundary
    for (size_t pi = 0; pi < plans.size(); ++pi) {
        for (const auto& ex : plans[pi].chunks) {
            if (ex.offset_bytes + ex.length_bytes > plan.partitions[pi].target_size_bytes) {
                err_out = "Used clusters on source partition exceed shrunk target size (" +
                          format_bytes(ex.offset_bytes + ex.length_bytes) + " > " +
                          format_bytes(plan.partitions[pi].target_size_bytes) +
                          "). Shrink source volume first.";
                return false;
            }
        }
    }

    if (!initialize_and_partition_target_disk(opts.target_disk_index, plan, opts.regenerate_disk_ids, log_cb, err_out)) {
        return false;
    }

    std::wstring dst_path = L"\\\\.\\PhysicalDrive" + std::to_wstring(opts.target_disk_index);
    HANDLE hdst = CreateFileW(dst_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (hdst == INVALID_HANDLE_VALUE) {
        err_out = "Cannot open target disk for writing: " + win32_error_text(GetLastError());
        return false;
    }
    DWORD ret_dasd = 0;
    DeviceIoControl(hdst, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0, nullptr, 0, &ret_dasd, nullptr);

    uint64_t total_bytes = 0;
    for (const auto& rp : plans) {
        for (const auto& c : rp.chunks) total_bytes += c.length_bytes;
    }

    struct CloneChunk {
        uint64_t target_abs = 0;
        std::vector<uint8_t> data;
    };
    std::mutex q_mtx;
    std::condition_variable cv_not_empty, cv_not_full;
    std::deque<CloneChunk> queue;
    bool reader_done = false;
    std::atomic<bool> failed{false};
    std::atomic<uint64_t> bad_sectors{0};
    std::string thr_err;
    uint64_t done = 0;
    const auto start_tp = std::chrono::steady_clock::now();

    emit_log(log_cb, "Direct High-Speed Cloning: " + format_bytes(total_bytes) + "...");

    std::thread writer([&]() {
        while (true) {
            CloneChunk ck;
            {
                std::unique_lock<std::mutex> lk(q_mtx);
                cv_not_empty.wait(lk, [&]() {
                    return !queue.empty() || reader_done || cancel_flag.load() || failed.load();
                });
                if (cancel_flag.load() || failed.load() || (queue.empty() && reader_done)) break;
                ck = std::move(queue.front());
                queue.pop_front();
                cv_not_full.notify_one();
            }
            if (!write_exact_at(hdst, ck.target_abs, ck.data.data(), static_cast<uint32_t>(ck.data.size()))) {
                std::lock_guard<std::mutex> lk(q_mtx);
                thr_err = "Target disk write error: " + win32_error_text(GetLastError());
                failed.store(true);
                cv_not_full.notify_all();
                break;
            }
            done += ck.data.size();
            if (progress_cb) {
                double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_tp).count();
                double spd = el > 0.05 ? static_cast<double>(done) / el : 0.0;
                double eta = (spd > 1.0 && total_bytes >= done)
                                 ? static_cast<double>(total_bytes - done) / spd : -1.0;
                LiveProgress lp;
                lp.bytes_processed = done;
                lp.bytes_total = total_bytes;
                lp.speed_bps = spd;
                lp.eta_seconds = eta;
                lp.bad_sectors_skipped = bad_sectors.load();
                lp.stage = "Cloning Disk-to-Disk";
                progress_cb(lp);
            }
        }
    });

    for (size_t pi = 0; pi < plans.size() && !cancel_flag.load() && !failed.load(); ++pi) {
        const auto& rp = plans[pi];
        HANDLE hsrc = CreateFileW(rp.source_device.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hsrc == INVALID_HANDLE_VALUE) {
            err_out = "Cannot open source handle: " + win32_error_text(GetLastError());
            failed.store(true);
            break;
        }
        DWORD d_ret = 0;
        DeviceIoControl(hsrc, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0, nullptr, 0, &d_ret, nullptr);

        for (const auto& ex : rp.chunks) {
            if (cancel_flag.load() || failed.load()) break;
            CloneChunk ck;
            ck.target_abs = plan.partitions[pi].target_offset_bytes + ex.offset_bytes;
            ck.data.resize(static_cast<size_t>(ex.length_bytes));
            uint64_t bad_cnt = 0;
            if (!read_exact_at(hsrc, rp.read_base_offset + ex.offset_bytes,
                               ck.data.data(), static_cast<uint32_t>(ex.length_bytes),
                               src_meta.sector_size, opts.skip_bad_sectors, bad_cnt)) {
                err_out = "Source read error: " + win32_error_text(GetLastError());
                failed.store(true);
                break;
            }
            if (bad_cnt > 0) bad_sectors.fetch_add(bad_cnt);

            {
                std::unique_lock<std::mutex> lk(q_mtx);
                cv_not_full.wait(lk, [&]() {
                    return queue.size() < 12 || cancel_flag.load() || failed.load();
                });
                if (cancel_flag.load() || failed.load()) break;
                queue.push_back(std::move(ck));
                cv_not_empty.notify_one();
            }
        }
        CloseHandle(hsrc);
    }

    {
        std::lock_guard<std::mutex> lk(q_mtx);
        reader_done = true;
    }
    cv_not_empty.notify_all();
    writer.join();

    FlushFileBuffers(hdst);
    CloseHandle(hdst);

    if (cancel_flag.load()) {
        err_out = "Disk clone cancelled.";
        return false;
    }
    if (failed.load()) {
        if (err_out.empty()) err_out = thr_err.empty() ? "Clone failed." : thr_err;
        return false;
    }

    if (opts.repair_boot) {
        if (!repair_target_boot_and_extend_fs(opts.target_disk_index, plan, log_cb, err_out)) {
            return false;
        }
    }

    emit_log(log_cb, "Direct Disk Clone completed successfully!");
    return true;
}

bool convert_vhd_to_gzimg(
    const std::wstring& vhd_path,
    BackupOptions opts,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out) {
    enable_backup_privileges();
    MountedVirtualDisk vhd;
    emit_log(log_cb, "Attaching VHD/VHDX virtual disk read-only: " + to_utf8(vhd_path));
    if (!vhd.attach_readonly(vhd_path, err_out)) return false;

    emit_log(log_cb, "Virtual disk mounted at PhysicalDrive" + std::to_string(vhd.disk_index()) + ".");
    opts.source_disk_index = vhd.disk_index();
    opts.use_vss = false;  // Virtual disk attached read-only is already static & consistent
    bool ok = backup_disk_to_gzimg(opts, cancel_flag, progress_cb, log_cb, err_out);
    vhd.detach();
    return ok;
}

bool clone_vhd_to_disk(
    const std::wstring& vhd_path,
    CloneOptions opts,
    std::atomic<bool>& cancel_flag,
    const ProgressCallback& progress_cb,
    const PipelineLogCallback& log_cb,
    std::string& err_out) {
    enable_backup_privileges();
    MountedVirtualDisk vhd;
    emit_log(log_cb, "Attaching VHD/VHDX virtual disk read-only: " + to_utf8(vhd_path));
    if (!vhd.attach_readonly(vhd_path, err_out)) return false;

    emit_log(log_cb, "Virtual disk mounted at PhysicalDrive" + std::to_string(vhd.disk_index()) + ".");
    opts.source_disk_index = vhd.disk_index();
    opts.use_vss = false;
    bool ok = clone_disk_to_disk(opts, cancel_flag, progress_cb, log_cb, err_out);
    vhd.detach();
    return ok;
}

}  // namespace ghazal
#endif
