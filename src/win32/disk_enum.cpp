#ifdef _WIN32
#include "win32/win_common.h"
#include "win32/disk_enum.h"
#include <winioctl.h>
#include <algorithm>
#include <cstring>

namespace ghazal {
namespace {

// Well-known GPT Partition Type GUIDs in Windows little-endian mixed layout.
constexpr std::array<uint8_t, 16> kGuidEfi = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B};
constexpr std::array<uint8_t, 16> kGuidMsr = {
    0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D,
    0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE};
constexpr std::array<uint8_t, 16> kGuidRecovery = {
    0xA4, 0xBB, 0x94, 0xDE, 0xD1, 0x06, 0x40, 0x4D,
    0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC};

std::string bus_type_str(int bus) {
    switch (bus) {
        case 1: return "SCSI";
        case 2: return "ATAPI";
        case 3: return "ATA";
        case 7: return "USB";
        case 8: return "RAID";
        case 11: return "SATA";
        case 12: return "SD";
        case 13: return "MMC";
        case 14: return "Virtual";
        case 17: return "NVMe";
        default: return "Disk";
    }
}

struct MappedVolume {
    uint32_t disk_index = 0;
    uint64_t offset_bytes = 0;
    uint64_t extent_bytes = 0;
    std::wstring volume_guid;  // without trailing slash
    std::string letter;
    std::string label;
    std::string fs_type;
    uint64_t used_bytes = 0;
    bool has_windows_dir = false;
};

std::vector<MappedVolume> collect_volumes() {
    std::vector<MappedVolume> list;
    wchar_t win_dir[MAX_PATH]{};
    GetWindowsDirectoryW(win_dir, MAX_PATH);
    std::string sys_letter;
    if (win_dir[0] != L'\0') sys_letter = std::string(1, static_cast<char>(toupper(win_dir[0])));

    wchar_t vol_name[MAX_PATH]{};
    HANDLE hFind = FindFirstVolumeW(vol_name, MAX_PATH);
    if (hFind == INVALID_HANDLE_VALUE) return list;

    do {
        std::wstring v_slash = vol_name;
        if (v_slash.empty()) continue;
        std::wstring v_no_slash = v_slash;
        if (v_no_slash.back() == L'\\') v_no_slash.pop_back();

        HANDLE hv = CreateFileW(v_no_slash.c_str(), 0,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_EXISTING, 0, nullptr);
        if (hv == INVALID_HANDLE_VALUE) continue;

        BYTE ext_buf[1024]{};
        DWORD returned = 0;
        BOOL ok = DeviceIoControl(hv, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                                  nullptr, 0, ext_buf, sizeof(ext_buf), &returned, nullptr);
        CloseHandle(hv);
        if (!ok) continue;

        const auto* exts = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(ext_buf);
        if (exts->NumberOfDiskExtents < 1) continue;

        MappedVolume mv;
        mv.disk_index = exts->Extents[0].DiskNumber;
        mv.offset_bytes = static_cast<uint64_t>(exts->Extents[0].StartingOffset.QuadPart);
        mv.extent_bytes = static_cast<uint64_t>(exts->Extents[0].ExtentLength.QuadPart);
        mv.volume_guid = v_no_slash;

        wchar_t paths[512]{};
        DWORD path_chars = 0;
        if (GetVolumePathNamesForVolumeNameW(v_slash.c_str(), paths, 512, &path_chars) && paths[0] != L'\0') {
            std::wstring p(paths);
            if (p.size() >= 2 && p[1] == L':') {
                mv.letter = std::string(1, static_cast<char>(toupper(p[0])));
            }
        }

        wchar_t label_w[128]{}, fs_w[64]{};
        if (GetVolumeInformationW(v_slash.c_str(), label_w, 128, nullptr, nullptr, nullptr, fs_w, 64)) {
            mv.label = to_utf8(label_w);
            mv.fs_type = to_utf8(fs_w);
        }

        ULARGE_INTEGER free_avail{}, total_bytes{}, total_free{};
        if (GetDiskFreeSpaceExW(v_slash.c_str(), &free_avail, &total_bytes, &total_free)) {
            if (total_bytes.QuadPart >= total_free.QuadPart) {
                mv.used_bytes = total_bytes.QuadPart - total_free.QuadPart;
            }
        }

        std::wstring check_win = v_slash + L"Windows\\System32\\ntoskrnl.exe";
        if (GetFileAttributesW(check_win.c_str()) != INVALID_FILE_ATTRIBUTES) {
            mv.has_windows_dir = true;
        }
        if (!mv.letter.empty() && mv.letter == sys_letter) {
            mv.has_windows_dir = true;
        }

        list.push_back(std::move(mv));
    } while (FindNextVolumeW(hFind, vol_name, MAX_PATH));

    FindVolumeClose(hFind);
    return list;
}

std::string trim_ascii(const char* s, size_t max_n) {
    if (!s) return {};
    std::string r;
    for (size_t i = 0; i < max_n && s[i] != '\0'; ++i) r.push_back(s[i]);
    while (!r.empty() && (r.back() == ' ' || r.back() == '\t')) r.pop_back();
    size_t st = 0;
    while (st < r.size() && (r[st] == ' ' || r[st] == '\t')) ++st;
    return r.substr(st);
}

}  // namespace

bool enumerate_physical_disks(std::vector<WinDiskInfo>& out_disks) {
    out_disks.clear();
    const auto volumes = collect_volumes();

    for (uint32_t idx = 0; idx < 32; ++idx) {
        std::wstring path = L"\\\\.\\PhysicalDrive" + std::to_wstring(idx);
        HANDLE hd = CreateFileW(path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_EXISTING, 0, nullptr);
        if (hd == INVALID_HANDLE_VALUE) {
            // Try metadata-only open in case access requires zero-rights query
            hd = CreateFileW(path.c_str(), 0,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, 0, nullptr);
            if (hd == INVALID_HANDLE_VALUE) continue;
        }

        WinDiskInfo di;
        di.disk_index = idx;

        GET_LENGTH_INFORMATION len_info{};
        DWORD got = 0;
        if (DeviceIoControl(hd, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                            &len_info, sizeof(len_info), &got, nullptr)) {
            di.size_bytes = static_cast<uint64_t>(len_info.Length.QuadPart);
        }

        DISK_GEOMETRY_EX geom{};
        if (DeviceIoControl(hd, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0,
                            &geom, sizeof(geom), &got, nullptr)) {
            if (geom.Geometry.BytesPerSector >= 512) {
                di.sector_size = geom.Geometry.BytesPerSector;
            }
            if (di.size_bytes == 0) {
                di.size_bytes = static_cast<uint64_t>(geom.DiskSize.QuadPart);
            }
        }

        STORAGE_PROPERTY_QUERY q{};
        q.PropertyId = StorageDeviceProperty;
        q.QueryType = PropertyStandardQuery;
        BYTE prop_buf[2048]{};
        if (DeviceIoControl(hd, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q),
                            prop_buf, sizeof(prop_buf), &got, nullptr)) {
            const auto* dd = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(prop_buf);
            di.is_removable = (dd->RemovableMedia != FALSE);
            di.bus_type_name = bus_type_str(static_cast<int>(dd->BusType));
            if (dd->VendorIdOffset && dd->VendorIdOffset < got) {
                di.model = trim_ascii(reinterpret_cast<const char*>(prop_buf + dd->VendorIdOffset),
                                      got - dd->VendorIdOffset);
            }
            if (dd->ProductIdOffset && dd->ProductIdOffset < got) {
                std::string prod = trim_ascii(reinterpret_cast<const char*>(prop_buf + dd->ProductIdOffset),
                                              got - dd->ProductIdOffset);
                if (!di.model.empty() && !prod.empty()) di.model += " ";
                di.model += prod;
            }
            if (dd->SerialNumberOffset && dd->SerialNumberOffset < got) {
                di.serial = trim_ascii(reinterpret_cast<const char*>(prop_buf + dd->SerialNumberOffset),
                                       got - dd->SerialNumberOffset);
            }
        }
        if (di.model.empty()) di.model = "PhysicalDrive" + std::to_string(idx);

        BYTE layout_buf[16384]{};
        if (DeviceIoControl(hd, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr, 0,
                            layout_buf, sizeof(layout_buf), &got, nullptr)) {
            const auto* lay = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX*>(layout_buf);
            if (lay->PartitionStyle == PARTITION_STYLE_MBR) {
                di.style = kPartStyleMbr;
                di.mbr_signature = lay->Mbr.Signature;
            } else if (lay->PartitionStyle == PARTITION_STYLE_GPT) {
                di.style = kPartStyleGpt;
                std::memcpy(di.gpt_disk_guid.data(), &lay->Gpt.DiskId, 16);
            }

            for (DWORD p = 0; p < lay->PartitionCount; ++p) {
                const auto& pe = lay->PartitionEntry[p];
                if (pe.PartitionLength.QuadPart <= 0) continue;
                if (pe.PartitionStyle == PARTITION_STYLE_MBR &&
                    pe.Mbr.PartitionType == PARTITION_ENTRY_UNUSED) continue;

                WinPartitionInfo pi;
                pi.partition_number = pe.PartitionNumber;
                pi.offset_bytes = static_cast<uint64_t>(pe.StartingOffset.QuadPart);
                pi.size_bytes = static_cast<uint64_t>(pe.PartitionLength.QuadPart);

                if (pe.PartitionStyle == PARTITION_STYLE_MBR) {
                    pi.mbr_type = pe.Mbr.PartitionType;
                    pi.boot_active = (pe.Mbr.BootIndicator != FALSE);
                    if (pi.mbr_type == 0x27) pi.role = kRoleRecovery;
                    else if (pi.mbr_type == 0xEF) pi.role = kRoleEfi;
                } else if (pe.PartitionStyle == PARTITION_STYLE_GPT) {
                    std::memcpy(pi.gpt_type_guid.data(), &pe.Gpt.PartitionType, 16);
                    std::memcpy(pi.gpt_part_guid.data(), &pe.Gpt.PartitionId, 16);
                    pi.gpt_attributes = pe.Gpt.Attributes;
                    if (pi.gpt_type_guid == kGuidEfi) pi.role = kRoleEfi;
                    else if (pi.gpt_type_guid == kGuidMsr) pi.role = kRoleMsr;
                    else if (pi.gpt_type_guid == kGuidRecovery) pi.role = kRoleRecovery;
                }

                // Match Windows Volume info if mounted
                for (const auto& mv : volumes) {
                    if (mv.disk_index == idx && mv.offset_bytes == pi.offset_bytes) {
                        pi.volume_guid = mv.volume_guid;
                        pi.letter = mv.letter;
                        pi.label = mv.label;
                        pi.fs_type = mv.fs_type;
                        pi.used_bytes = mv.used_bytes;
                        if (mv.has_windows_dir) {
                            pi.is_system_drive = true;
                            pi.role = kRoleWindowsOs;
                            di.is_boot_os_disk = true;
                        } else if (pi.role == kRoleUnknown) {
                            if (pi.boot_active && pi.size_bytes <= 1024ULL * 1024ULL * 1024ULL) {
                                pi.role = kRoleSystemReserved;
                            } else {
                                pi.role = kRoleData;
                            }
                        }
                        break;
                    }
                }
                if (pi.fs_type.empty() && pi.role == kRoleEfi) pi.fs_type = "FAT32";
                if (pi.fs_type.empty() && pi.role == kRoleMsr) pi.fs_type = "MSR";
                if (pi.used_bytes == 0 && pi.role != kRoleMsr) {
                    pi.used_bytes = pi.size_bytes;
                }
                di.partitions.push_back(std::move(pi));
            }
            std::sort(di.partitions.begin(), di.partitions.end(),
                      [](const WinPartitionInfo& a, const WinPartitionInfo& b) {
                          return a.offset_bytes < b.offset_bytes;
                      });
        }

        CloseHandle(hd);
        if (di.size_bytes > 0) out_disks.push_back(std::move(di));
    }
    return true;
}

bool build_gz_disk_meta(const WinDiskInfo& disk, GzDiskMeta& out_meta) {
    out_meta = GzDiskMeta{};
    out_meta.source_disk_bytes = disk.size_bytes;
    out_meta.sector_size = disk.sector_size ? disk.sector_size : 512;
    out_meta.style = disk.style;
    out_meta.mbr_signature = disk.mbr_signature;
    out_meta.gpt_disk_guid = disk.gpt_disk_guid;
    out_meta.disk_model = disk.model;
    out_meta.os_description = (disk.style == kPartStyleGpt ? "UEFI/GPT" : "Legacy/MBR");

    // Read first 34 sectors (MBR + Primary GPT Header/Entries) verbatim.
    std::wstring path = L"\\\\.\\PhysicalDrive" + std::to_wstring(disk.disk_index);
    HANDLE hd = CreateFileW(path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr);
    if (hd != INVALID_HANDLE_VALUE) {
        const uint32_t blob_bytes = out_meta.sector_size * 34U;
        out_meta.mbr_and_gpt_header_blob.resize(blob_bytes);
        DWORD read = 0;
        if (!ReadFile(hd, out_meta.mbr_and_gpt_header_blob.data(), blob_bytes, &read, nullptr)) {
            out_meta.mbr_and_gpt_header_blob.clear();
        } else {
            out_meta.mbr_and_gpt_header_blob.resize(read);
        }
        CloseHandle(hd);
    }

    uint32_t i = 0;
    for (const auto& p : disk.partitions) {
        GzPartitionMeta gm;
        gm.index = i++;
        gm.offset_bytes = p.offset_bytes;
        gm.size_bytes = p.size_bytes;
        gm.used_bytes = p.used_bytes;
        gm.sector_size = out_meta.sector_size;
        gm.mbr_type = p.mbr_type;
        gm.boot_active = p.boot_active;
        gm.gpt_type_guid = p.gpt_type_guid;
        gm.gpt_part_guid = p.gpt_part_guid;
        gm.gpt_attributes = p.gpt_attributes;
        gm.role = p.role;
        gm.fs_type = p.fs_type.empty() ? "RAW" : p.fs_type;
        gm.label = p.label;
        gm.letter = p.letter;
        out_meta.partitions.push_back(std::move(gm));
    }
    return true;
}

}  // namespace ghazal
#endif
