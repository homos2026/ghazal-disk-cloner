#ifdef _WIN32
#include "win32/win_common.h"
#include "win32/vhd_mount.h"

#include <virtdisk.h>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <thread>
#include <vector>

namespace ghazal {
namespace {

// Microsoft Virtual Storage Vendor GUID {EC984AEC-A0F9-47E9-901F-71415A66345B}
constexpr GUID kMsVhdVendor = {
    0xEC984AEC, 0xA0F9, 0x47E9, {0x90, 0x1F, 0x71, 0x41, 0x5A, 0x66, 0x34, 0x5B}
};

#ifndef VIRTUAL_STORAGE_TYPE_DEVICE_VHD
#define VIRTUAL_STORAGE_TYPE_DEVICE_VHD 2
#endif
#ifndef VIRTUAL_STORAGE_TYPE_DEVICE_VHDX
#define VIRTUAL_STORAGE_TYPE_DEVICE_VHDX 3
#endif

ULONG detect_device_id(const std::wstring& path) {
    std::wstring low = path;
    for (auto& ch : low) ch = static_cast<wchar_t>(towlower(ch));
    if (low.size() >= 5 && low.substr(low.size() - 5) == L".vhdx") {
        return VIRTUAL_STORAGE_TYPE_DEVICE_VHDX;
    }
    return VIRTUAL_STORAGE_TYPE_DEVICE_VHD;
}

bool parse_physical_drive_index(const std::wstring& path, uint32_t& idx_out) {
    std::wstring low = path;
    for (auto& ch : low) ch = static_cast<wchar_t>(towlower(ch));
    const std::wstring prefix = L"physicaldrive";
    auto pos = low.find(prefix);
    if (pos == std::wstring::npos) return false;
    pos += prefix.size();
    if (pos >= low.size() || !iswdigit(low[pos])) return false;
    idx_out = static_cast<uint32_t>(_wtoi(low.c_str() + pos));
    return true;
}

}  // namespace

MountedVirtualDisk::~MountedVirtualDisk() {
    detach();
}

void MountedVirtualDisk::detach() {
    if (handle_) {
        HANDLE h = reinterpret_cast<HANDLE>(handle_);
        if (attached_) {
            DetachVirtualDisk(h, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
            attached_ = false;
        }
        CloseHandle(h);
        handle_ = nullptr;
    }
    phys_path_.clear();
    disk_index_ = 0;
}

bool MountedVirtualDisk::attach_readonly(const std::wstring& vhd_or_vhdx_path, std::string& err_out) {
    detach();
    if (vhd_or_vhdx_path.empty()) {
        err_out = "Virtual disk path is empty.";
        return false;
    }
    if (!LoadLibraryW(L"virtdisk.dll")) {
        err_out = "virtdisk.dll is not available in this Windows/WinPE environment.";
        return false;
    }

    VIRTUAL_STORAGE_TYPE vst{};
    vst.DeviceId = detect_device_id(vhd_or_vhdx_path);
    vst.VendorId = kMsVhdVendor;

    OPEN_VIRTUAL_DISK_PARAMETERS open_params{};
    open_params.Version = OPEN_VIRTUAL_DISK_VERSION_1;
    open_params.Version1.RWDepth = OPEN_VIRTUAL_DISK_RW_DEPTH_DEFAULT;

    HANDLE hVhd = INVALID_HANDLE_VALUE;
    DWORD rc = OpenVirtualDisk(
        &vst,
        vhd_or_vhdx_path.c_str(),
        static_cast<VIRTUAL_DISK_ACCESS_MASK>(VIRTUAL_DISK_ACCESS_ATTACH_RO | VIRTUAL_DISK_ACCESS_GET_INFO),
        OPEN_VIRTUAL_DISK_FLAG_NONE,
        &open_params,
        &hVhd);
    if (rc != ERROR_SUCCESS) {
        // Retry with VIRTUAL_DISK_ACCESS_ALL for strict Windows 7 / policy drivers
        rc = OpenVirtualDisk(
            &vst,
            vhd_or_vhdx_path.c_str(),
            VIRTUAL_DISK_ACCESS_ALL,
            OPEN_VIRTUAL_DISK_FLAG_NONE,
            &open_params,
            &hVhd);
    }
    if (rc != ERROR_SUCCESS || hVhd == INVALID_HANDLE_VALUE) {
        err_out = "OpenVirtualDisk failed: " + win32_error_text(rc);
        return false;
    }

    ATTACH_VIRTUAL_DISK_PARAMETERS attach_params{};
    attach_params.Version = ATTACH_VIRTUAL_DISK_VERSION_1;
    rc = AttachVirtualDisk(
        hVhd,
        nullptr,
        ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY,
        0,
        &attach_params,
        nullptr);
    if (rc != ERROR_SUCCESS) {
        CloseHandle(hVhd);
        err_out = "AttachVirtualDisk failed: " + win32_error_text(rc);
        return false;
    }

    handle_ = hVhd;
    attached_ = true;

    std::vector<wchar_t> path_buf(512, L'\0');
    ULONG path_sz = static_cast<ULONG>(path_buf.size() * sizeof(wchar_t));
    rc = GetVirtualDiskPhysicalPath(hVhd, &path_sz, path_buf.data());
    if (rc == ERROR_INSUFFICIENT_BUFFER) {
        path_buf.resize(path_sz / sizeof(wchar_t) + 4, L'\0');
        rc = GetVirtualDiskPhysicalPath(hVhd, &path_sz, path_buf.data());
    }
    if (rc != ERROR_SUCCESS) {
        detach();
        err_out = "GetVirtualDiskPhysicalPath failed: " + win32_error_text(rc);
        return false;
    }

    phys_path_ = path_buf.data();
    if (!parse_physical_drive_index(phys_path_, disk_index_)) {
        detach();
        err_out = "Unexpected virtual disk physical path: " + to_utf8(phys_path_);
        return false;
    }

    // Wait briefly so Windows enumerates mounted partitions inside the attached VHD/VHDX
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    return true;
}

}  // namespace ghazal
#endif
