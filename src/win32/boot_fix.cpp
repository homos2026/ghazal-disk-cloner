#ifdef _WIN32
#include "win32/win_common.h"
#include "win32/boot_fix.h"
#include "win32/crypto_cng.h"
#include "win32/disk_enum.h"
#include <winioctl.h>
#include <sstream>
#include <thread>

namespace ghazal {
namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;

void log_line(const LogCallback& cb, const std::string& msg) {
    if (cb) cb(msg);
}

std::vector<wchar_t> find_free_drive_letters(size_t count) {
    DWORD mask = GetLogicalDrives();
    std::vector<wchar_t> out;
    // Prefer high letters (W..N) to stay out of C/D/E user drives
    for (int i = 22; i >= 10 && out.size() < count; --i) {
        if ((mask & (1U << i)) == 0) {
            out.push_back(static_cast<wchar_t>(L'A' + i));
        }
    }
    return out;
}

bool dismount_disk_volumes(uint32_t disk_index) {
    std::vector<WinDiskInfo> disks;
    enumerate_physical_disks(disks);
    for (const auto& d : disks) {
        if (d.disk_index != disk_index) continue;
        for (const auto& p : d.partitions) {
            if (p.volume_guid.empty()) continue;
            HANDLE hv = CreateFileW(p.volume_guid.c_str(), GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
            if (hv != INVALID_HANDLE_VALUE) {
                DWORD ret = 0;
                DeviceIoControl(hv, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr);
                DeviceIoControl(hv, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr);
                CloseHandle(hv);
            }
        }
    }
    return true;
}

bool format_efi_fat32_quick(uint32_t disk_index, uint32_t part_num_1based) {
    std::ostringstream ss;
    ss << "select disk " << disk_index << "\r\n"
       << "select partition " << part_num_1based << "\r\n"
       << "format fs=fat32 quick label=\"SYSTEM\"\r\n";
    auto r = run_diskpart_script(ss.str());
    return r.exit_code == 0;
}

}  // namespace

bool initialize_and_partition_target_disk(
    uint32_t target_disk_index,
    const TargetLayoutPlan& plan,
    bool regenerate_disk_ids,
    const LogCallback& log_cb,
    std::string& err_out) {
    if (!plan.ok || plan.partitions.empty()) {
        err_out = "Invalid target partition plan.";
        return false;
    }

    log_line(log_cb, "Locking & dismounting volumes on Disk " + std::to_string(target_disk_index) + "...");
    dismount_disk_volumes(target_disk_index);

    // Clear existing layout first using Diskpart clean (reliable across Win7..Win11 & WinPE)
    {
        std::ostringstream ss;
        ss << "select disk " << target_disk_index << "\r\n"
           << "online disk noerr\r\n"
           << "attributes disk clear readonly noerr\r\n"
           << "clean\r\n";
        if (plan.style == kPartStyleGpt) {
            ss << "convert gpt\r\n";
        } else {
            ss << "convert mbr\r\n";
        }
        auto r = run_diskpart_script(ss.str());
        if (r.exit_code != 0) {
            err_out = "Diskpart clean/convert failed: " + r.output;
            return false;
        }
    }

    // Now write exact partition offsets/sizes via IOCTL_DISK_SET_DRIVE_LAYOUT_EX
    std::wstring path = L"\\\\.\\PhysicalDrive" + std::to_wstring(target_disk_index);
    HANDLE hd = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr);
    if (hd == INVALID_HANDLE_VALUE) {
        err_out = "Cannot open target disk for partitioning: " + win32_error_text(GetLastError());
        return false;
    }

    const size_t nparts = plan.partitions.size();
    const size_t alloc_entries = (plan.style == kPartStyleMbr) ? std::max<size_t>(4, nparts) : nparts;
    const size_t buf_sz = sizeof(DRIVE_LAYOUT_INFORMATION_EX) +
                          (alloc_entries > 0 ? (alloc_entries - 1) * sizeof(PARTITION_INFORMATION_EX) : 0);
    std::vector<uint8_t> buf(buf_sz, 0);
    auto* lay = reinterpret_cast<DRIVE_LAYOUT_INFORMATION_EX*>(buf.data());
    lay->PartitionCount = static_cast<DWORD>(alloc_entries);

    if (plan.style == kPartStyleGpt) {
        lay->PartitionStyle = PARTITION_STYLE_GPT;
        lay->Gpt.StartingUsableOffset.QuadPart = 34LL * static_cast<LONGLONG>(plan.sector_size);
        const LONGLONG tail_bytes = 34LL * static_cast<LONGLONG>(plan.sector_size);
        lay->Gpt.UsableLength.QuadPart =
            static_cast<LONGLONG>(plan.target_disk_bytes) - lay->Gpt.StartingUsableOffset.QuadPart - tail_bytes;
        lay->Gpt.MaxPartitionCount = 128;

        GUID disk_guid{};
        if (regenerate_disk_ids) {
            random_bytes(reinterpret_cast<uint8_t*>(&disk_guid), sizeof(disk_guid));
            disk_guid.Data3 = (disk_guid.Data3 & 0x0FFFU) | 0x4000U;
            disk_guid.Data4[0] = (disk_guid.Data4[0] & 0x3FU) | 0x80U;
        } else {
            // Will match source disk GUID unless identical disk attached
            random_bytes(reinterpret_cast<uint8_t*>(&disk_guid), sizeof(disk_guid));
        }
        lay->Gpt.DiskId = disk_guid;

        for (size_t i = 0; i < nparts; ++i) {
            const auto& pp = plan.partitions[i];
            auto& pe = lay->PartitionEntry[i];
            pe.PartitionStyle = PARTITION_STYLE_GPT;
            pe.StartingOffset.QuadPart = static_cast<LONGLONG>(pp.target_offset_bytes);
            pe.PartitionLength.QuadPart = static_cast<LONGLONG>(pp.target_size_bytes);
            pe.PartitionNumber = static_cast<DWORD>(i + 1);
            pe.RewritePartition = TRUE;
            std::memcpy(&pe.Gpt.PartitionType, pp.source_meta.gpt_type_guid.data(), 16);

            // Check if source GPT type GUID was blank (fallback to Basic Data)
            bool all_zero = true;
            for (uint8_t b : pp.source_meta.gpt_type_guid) {
                if (b != 0) { all_zero = false; break; }
            }
            if (all_zero) {
                const uint8_t basic_guid[16] = {
                    0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7};
                std::memcpy(&pe.Gpt.PartitionType, basic_guid, 16);
            }

            if (regenerate_disk_ids) {
                GUID pguid{};
                random_bytes(reinterpret_cast<uint8_t*>(&pguid), sizeof(pguid));
                pguid.Data3 = (pguid.Data3 & 0x0FFFU) | 0x4000U;
                pguid.Data4[0] = (pguid.Data4[0] & 0x3FU) | 0x80U;
                pe.Gpt.PartitionId = pguid;
            } else {
                std::memcpy(&pe.Gpt.PartitionId, pp.source_meta.gpt_part_guid.data(), 16);
            }
            pe.Gpt.Attributes = pp.source_meta.gpt_attributes;
        }
    } else {
        lay->PartitionStyle = PARTITION_STYLE_MBR;
        uint32_t sig = 0;
        random_bytes(reinterpret_cast<uint8_t*>(&sig), sizeof(sig));
        if (sig == 0) sig = 0x475A414CU;
        lay->Mbr.Signature = sig;

        for (size_t i = 0; i < nparts; ++i) {
            const auto& pp = plan.partitions[i];
            auto& pe = lay->PartitionEntry[i];
            pe.PartitionStyle = PARTITION_STYLE_MBR;
            pe.StartingOffset.QuadPart = static_cast<LONGLONG>(pp.target_offset_bytes);
            pe.PartitionLength.QuadPart = static_cast<LONGLONG>(pp.target_size_bytes);
            pe.PartitionNumber = static_cast<DWORD>(i + 1);
            pe.RewritePartition = TRUE;
            pe.Mbr.PartitionType = static_cast<BYTE>(pp.source_meta.mbr_type ? pp.source_meta.mbr_type : 0x07);
            pe.Mbr.BootIndicator = pp.source_meta.boot_active ? TRUE : FALSE;
            pe.Mbr.RecognizedPartition = TRUE;
            pe.Mbr.HiddenSectors = static_cast<DWORD>(pp.target_offset_bytes / plan.sector_size);
        }
    }

    DWORD ret = 0;
    BOOL ok = DeviceIoControl(hd, IOCTL_DISK_SET_DRIVE_LAYOUT_EX,
                              buf.data(), static_cast<DWORD>(buf.size()),
                              nullptr, 0, &ret, nullptr);
    if (!ok) {
        DWORD e = GetLastError();
        CloseHandle(hd);
        err_out = "IOCTL_DISK_SET_DRIVE_LAYOUT_EX failed: " + win32_error_text(e);
        return false;
    }

    DeviceIoControl(hd, IOCTL_DISK_UPDATE_PROPERTIES, nullptr, 0, nullptr, 0, &ret, nullptr);
    CloseHandle(hd);

    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    log_line(log_cb, "Target partition layout applied cleanly (" +
                         std::string(plan.style == kPartStyleGpt ? "GPT / UEFI" : "MBR / Legacy") +
                         ", " + std::to_string(nparts) + " partitions).");
    return true;
}

bool repair_target_boot_and_extend_fs(
    uint32_t target_disk_index,
    const TargetLayoutPlan& plan,
    const LogCallback& log_cb,
    std::string& err_out) {
    // Ask Windows to rescan disk properties so newly written filesystems appear as volumes.
    {
        std::wstring path = L"\\\\.\\PhysicalDrive" + std::to_wstring(target_disk_index);
        HANDLE hd = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_EXISTING, 0, nullptr);
        if (hd != INVALID_HANDLE_VALUE) {
            DWORD ret = 0;
            DeviceIoControl(hd, IOCTL_DISK_UPDATE_PROPERTIES, nullptr, 0, nullptr, 0, &ret, nullptr);
            CloseHandle(hd);
        }
    }

    run_diskpart_script("rescan\r\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    std::vector<WinDiskInfo> disks;
    enumerate_physical_disks(disks);
    const WinDiskInfo* target_disk = nullptr;
    for (const auto& d : disks) {
        if (d.disk_index == target_disk_index) {
            target_disk = &d;
            break;
        }
    }
    if (!target_disk) {
        err_out = "Target disk vanished after partition refresh.";
        return false;
    }

    // Identify Boot (EFI / System Reserved) and Windows OS partition numbers (1-based for diskpart).
    uint32_t efi_or_sysres_num = 0;
    uint32_t os_part_num = 0;
    bool needs_extend = false;

    for (size_t i = 0; i < plan.partitions.size(); ++i) {
        const auto& pp = plan.partitions[i];
        uint32_t part_num = static_cast<uint32_t>(i + 1);
        for (const auto& tp : target_disk->partitions) {
            if (tp.offset_bytes == pp.target_offset_bytes) {
                part_num = tp.partition_number;
                break;
            }
        }
        if (pp.source_meta.role == kRoleEfi || pp.source_meta.role == kRoleSystemReserved ||
            (plan.style == kPartStyleMbr && pp.source_meta.boot_active)) {
            if (efi_or_sysres_num == 0) efi_or_sysres_num = part_num;
        }
        if (pp.source_meta.role == kRoleWindowsOs) {
            os_part_num = part_num;
            needs_extend = pp.needs_fs_extend;
        }
    }

    if (os_part_num == 0) {
        // Data-only disk image without Windows OS -> nothing to fix
        log_line(log_cb, "No Windows OS partition detected; skipping boot repair.");
        return true;
    }

    // Ensure NTFS filesystem on expanded OS partition matches the new larger partition size.
    if (needs_extend) {
        log_line(log_cb, "Extending NTFS filesystem on Windows partition to fill new SSD space...");
        std::ostringstream ss;
        ss << "select disk " << target_disk_index << "\r\n"
           << "select partition " << os_part_num << "\r\n"
           << "extend filesystem\r\n";
        auto r = run_diskpart_script(ss.str());
        if (r.exit_code != 0) {
            // Fallback: classic `extend` without size
            std::ostringstream ss2;
            ss2 << "select disk " << target_disk_index << "\r\n"
                << "select partition " << os_part_num << "\r\n"
                << "extend\r\n";
            r = run_diskpart_script(ss2.str());
        }
        log_line(log_cb, r.exit_code == 0
                             ? "NTFS filesystem extended cleanly."
                             : ("NTFS extend note: " + r.output));
    }

    // Assign temporary letters for boot repair
    auto letters = find_free_drive_letters(2);
    if (letters.size() < 2) {
        err_out = "No free drive letters available for boot repair.";
        return false;
    }
    const char os_ltr = static_cast<char>(letters[0]);
    const char boot_ltr = static_cast<char>(letters[1]);

    auto assign_letter = [&](uint32_t part_num, char ltr) {
        std::ostringstream ss;
        ss << "select disk " << target_disk_index << "\r\n"
           << "select partition " << part_num << "\r\n"
           << "assign letter=" << ltr << " noerr\r\n";
        return run_diskpart_script(ss.str()).exit_code == 0;
    };
    auto remove_letter = [&](uint32_t part_num, char ltr) {
        std::ostringstream ss;
        ss << "select disk " << target_disk_index << "\r\n"
           << "select partition " << part_num << "\r\n"
           << "remove letter=" << ltr << " noerr\r\n";
        run_diskpart_script(ss.str());
    };

    if (!assign_letter(os_part_num, os_ltr)) {
        log_line(log_cb, "Warning: could not assign temp drive letter to OS partition for bcdboot.");
        return true;
    }

    const uint32_t target_boot_part = (efi_or_sysres_num != 0) ? efi_or_sysres_num : os_part_num;
    const bool separate_boot = (target_boot_part != os_part_num);
    if (separate_boot && !assign_letter(target_boot_part, boot_ltr)) {
        remove_letter(os_part_num, os_ltr);
        log_line(log_cb, "Warning: could not assign temp letter to EFI/System partition.");
        return true;
    }

    const char actual_boot_ltr = separate_boot ? boot_ltr : os_ltr;
    const std::wstring os_win_dir = std::wstring(1, static_cast<wchar_t>(os_ltr)) + L":\\Windows";

    if (GetFileAttributesW(os_win_dir.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (plan.style == kPartStyleGpt) {
            log_line(log_cb, "Repairing UEFI/GPT bootloader via bcdboot...");
            std::wstring cmd = L"bcdboot.exe \"" + os_win_dir + L"\" /s " +
                               std::wstring(1, static_cast<wchar_t>(actual_boot_ltr)) + L": /f UEFI";
            auto br = run_hidden_cmd(cmd);
            if (br.exit_code != 0) {
                log_line(log_cb, "Formatting EFI partition and retrying bcdboot UEFI...");
                if (separate_boot && format_efi_fat32_quick(target_disk_index, target_boot_part)) {
                    assign_letter(target_boot_part, boot_ltr);
                    br = run_hidden_cmd(cmd);
                }
            }
            log_line(log_cb, br.exit_code == 0
                                 ? "UEFI Bootloader (EFI + BCD) repaired successfully."
                                 : ("bcdboot UEFI warning: " + br.output));
        } else {
            log_line(log_cb, "Repairing Legacy BIOS/MBR bootloader (Active + bootsect + bcdboot)...");
            {
                std::ostringstream ss;
                ss << "select disk " << target_disk_index << "\r\n"
                   << "select partition " << target_boot_part << "\r\n"
                   << "active\r\n";
                run_diskpart_script(ss.str());
            }
            std::wstring bs_cmd = L"bootsect.exe /nt60 " +
                                  std::wstring(1, static_cast<wchar_t>(actual_boot_ltr)) +
                                  L": /force /mbr";
            run_hidden_cmd(bs_cmd);

            std::wstring cmd = L"bcdboot.exe \"" + os_win_dir + L"\" /s " +
                               std::wstring(1, static_cast<wchar_t>(actual_boot_ltr)) + L": /f BIOS";
            auto br = run_hidden_cmd(cmd);
            log_line(log_cb, br.exit_code == 0
                                 ? "Legacy BIOS Bootloader (MBR + BOOTMGR/BCD) repaired successfully."
                                 : ("bcdboot BIOS warning: " + br.output));
        }
    }

    if (separate_boot) remove_letter(target_boot_part, boot_ltr);
    remove_letter(os_part_num, os_ltr);
    return true;
}

}  // namespace ghazal
#endif
