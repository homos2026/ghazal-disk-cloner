#pragma once
#ifdef _WIN32
#include <cstdint>
#include <string>

namespace ghazal {

/// RAII wrapper around Windows Virtual Disk API (virtdisk.dll).
/// Attaches a .vhd or .vhdx file read-only as a \\.\PhysicalDriveN device
/// and detaches it automatically when destroyed.
class MountedVirtualDisk {
public:
    MountedVirtualDisk() = default;
    ~MountedVirtualDisk();
    MountedVirtualDisk(const MountedVirtualDisk&) = delete;
    MountedVirtualDisk& operator=(const MountedVirtualDisk&) = delete;

    bool attach_readonly(const std::wstring& vhd_or_vhdx_path, std::string& err_out);
    void detach();

    bool is_attached() const noexcept { return attached_; }
    uint32_t disk_index() const noexcept { return disk_index_; }
    const std::wstring& physical_path() const noexcept { return phys_path_; }

private:
    void* handle_ = nullptr;
    bool attached_ = false;
    uint32_t disk_index_ = 0;
    std::wstring phys_path_;
};

}  // namespace ghazal
#endif
