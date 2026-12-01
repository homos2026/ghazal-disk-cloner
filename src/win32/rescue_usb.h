#pragma once
#ifdef _WIN32
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace ghazal {

struct RescueUsbOptions {
    uint32_t target_usb_disk_index = 0;
    std::wstring source_wim_path;   // Empty = auto-detect system WinRE/WinPE WIM
    bool dual_partition_ntfs_data = true;  // 2GB FAT32 Boot + NTFS Data partition for >4GB images
};

using UsbLogCallback = std::function<void(const std::string&)>;

/// Searches standard Windows Recovery / ADK locations for a WinPE/WinRE .wim file.
std::wstring auto_detect_winpe_wim();

/// Creates a Dual-Boot (Legacy BIOS + UEFI x64) WinPE Rescue USB drive containing
/// this GhazalAuto_Cloner executable configured to auto-launch at boot.
bool build_dual_rescue_usb(
    const RescueUsbOptions& opts,
    std::atomic<bool>& cancel_flag,
    const UsbLogCallback& log_cb,
    std::string& err_out);

}  // namespace ghazal
#endif
