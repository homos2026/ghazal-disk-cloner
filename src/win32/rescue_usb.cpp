#ifdef _WIN32
#include "win32/win_common.h"
#include "win32/rescue_usb.h"
#include "win32/disk_enum.h"

#include <algorithm>
#include <sstream>
#include <vector>

namespace ghazal {
namespace {

void usb_log(const UsbLogCallback& cb, const std::string& msg) {
    if (cb) cb(msg);
}

bool file_exists_w(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring find_boot_sdi() {
    const wchar_t* candidates[] = {
        L"C:\\Windows\\Boot\\DVD\\EFI\\boot.sdi",
        L"C:\\Windows\\Boot\\DVD\\PCAT\\boot.sdi",
        L"C:\\Windows\\System32\\boot.sdi",
    };
    for (const auto* c : candidates) {
        if (file_exists_w(c)) return c;
    }
    return {};
}

wchar_t pick_free_letter(wchar_t avoid = L'\0') {
    DWORD mask = GetLogicalDrives();
    for (int i = 22; i >= 12; --i) {
        wchar_t ch = static_cast<wchar_t>(L'A' + i);
        if (ch != avoid && (mask & (1U << i)) == 0) return ch;
    }
    return L'\0';
}

std::string extract_guid_from_bcdedit(const std::string& out) {
    auto l = out.find('{');
    auto r = out.find('}', l == std::string::npos ? 0 : l);
    if (l != std::string::npos && r != std::string::npos && r > l) {
        return out.substr(l, r - l + 1);
    }
    return {};
}

bool configure_winpe_bcd_store(const std::wstring& bcd_path, const UsbLogCallback& log_cb, std::string& err_out) {
    std::wstring q = L"\"" + bcd_path + L"\"";

    // Clean any default Windows OS entry copied by bcdboot so only Rescue WinPE appears
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /delete {default} /f");

    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /create {ramdiskoptions}");
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set {ramdiskoptions} ramdisksdidevice boot");
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set {ramdiskoptions} ramdisksdipath \\Boot\\boot.sdi");

    auto cr = run_hidden_cmd(
        L"bcdedit.exe /store " + q +
        L" /create /d \"GHAZAL AUTO Disk Cloner Pro (WinPE)\" /application osloader");
    std::string guid = extract_guid_from_bcdedit(cr.output);
    if (guid.empty()) {
        err_out = "bcdedit failed to create WinPE loader entry: " + cr.output;
        return false;
    }
    std::wstring wguid = to_wide(guid);
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set " + wguid + L" device ramdisk=[boot]\\sources\\boot.wim,{ramdiskoptions}");
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set " + wguid + L" osdevice ramdisk=[boot]\\sources\\boot.wim,{ramdiskoptions}");
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set " + wguid + L" path \\Windows\\System32\\winload.exe");
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set " + wguid + L" systemroot \\Windows");
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set " + wguid + L" detecthal Yes");
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set " + wguid + L" winpe Yes");
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set {bootmgr} default " + wguid);
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set {bootmgr} displayorder " + wguid);
    run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set {bootmgr} timeout 2");

    // Check if UEFI store needs winload.efi instead of winload.exe
    if (bcd_path.find(L"EFI") != std::wstring::npos || bcd_path.find(L"efi") != std::wstring::npos) {
        run_hidden_cmd(L"bcdedit.exe /store " + q + L" /set " + wguid + L" path \\Windows\\System32\\winload.efi");
    }

    usb_log(log_cb, "Configured WinPE BCD store: " + to_utf8(bcd_path));
    return true;
}

}  // namespace

std::wstring auto_detect_winpe_wim() {
    // 1. Check reagentc /info for active WinRE location
    auto r = run_hidden_cmd(L"reagentc.exe /info");
    if (r.exit_code == 0) {
        auto pos = r.output.find("\\\\?\\GLOBALROOT");
        if (pos == std::string::npos) pos = r.output.find(":\\");
        // Prefer standard local paths when reagentc confirms WinRE is present
    }

    const wchar_t* paths[] = {
        L"C:\\Windows\\System32\\Recovery\\winre.wim",
        L"C:\\Recovery\\WindowsRE\\winre.wim",
        L"C:\\Program Files (x86)\\Windows Kits\\10\\Assessment and Deployment Kit\\Windows Preinstallation Environment\\amd64\\en-us\\winpe.wim",
        L"C:\\Program Files (x86)\\Windows Kits\\11\\Assessment and Deployment Kit\\Windows Preinstallation Environment\\amd64\\en-us\\winpe.wim",
    };
    for (const auto* p : paths) {
        if (file_exists_w(p)) return p;
    }

    // Search mounted Recovery partition volumes if hidden
    wchar_t vol_name[MAX_PATH]{};
    HANDLE hFind = FindFirstVolumeW(vol_name, MAX_PATH);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            std::wstring candidate = std::wstring(vol_name) + L"Recovery\\WindowsRE\\winre.wim";
            if (file_exists_w(candidate)) {
                FindVolumeClose(hFind);
                return candidate;
            }
        } while (FindNextVolumeW(hFind, vol_name, MAX_PATH));
        FindVolumeClose(hFind);
    }
    return {};
}

bool build_dual_rescue_usb(
    const RescueUsbOptions& opts,
    std::atomic<bool>& cancel_flag,
    const UsbLogCallback& log_cb,
    std::string& err_out) {
    enable_backup_privileges();

    std::vector<WinDiskInfo> disks;
    enumerate_physical_disks(disks);
    const WinDiskInfo* usb = nullptr;
    for (const auto& d : disks) {
        if (d.disk_index == opts.target_usb_disk_index) { usb = &d; break; }
    }
    if (!usb) {
        err_out = "Selected USB disk was not found.";
        return false;
    }
    if (usb->is_boot_os_disk) {
        err_out = "Refusing to format the active Windows OS disk as a USB drive!";
        return false;
    }

    std::wstring wim_src = opts.source_wim_path.empty() ? auto_detect_winpe_wim() : opts.source_wim_path;
    if (wim_src.empty() || !file_exists_w(wim_src)) {
        err_out = "No winre.wim / winpe.wim found automatically. Select a Windows boot.wim or winre.wim file manually.";
        return false;
    }

    std::wstring sdi_src = find_boot_sdi();
    if (sdi_src.empty()) {
        err_out = "Missing Windows boot.sdi in C:\\Windows\\Boot.";
        return false;
    }

    wchar_t boot_ltr = pick_free_letter();
    wchar_t data_ltr = pick_free_letter(boot_ltr);
    if (boot_ltr == L'\0') {
        err_out = "No free drive letter available.";
        return false;
    }

    usb_log(log_cb, "Partitioning USB Disk " + std::to_string(usb->disk_index) +
                        " (Dual Legacy BIOS + UEFI FAT32 Boot + NTFS Data)...");

    const bool make_split = opts.dual_partition_ntfs_data &&
                            usb->size_bytes >= (6ULL * 1024ULL * 1024ULL * 1024ULL) &&
                            data_ltr != L'\0';
    {
        std::ostringstream ss;
        ss << "select disk " << usb->disk_index << "\r\n"
           << "online disk noerr\r\n"
           << "attributes disk clear readonly noerr\r\n"
           << "clean\r\n"
           << "convert mbr\r\n";
        if (make_split) {
            ss << "create partition primary size=2048\r\n"
               << "format fs=fat32 quick label=\"GHAZAL_BOOT\"\r\n"
               << "active\r\n"
               << "assign letter=" << static_cast<char>(boot_ltr) << "\r\n"
               << "create partition primary\r\n"
               << "format fs=ntfs quick label=\"GHAZAL_DATA\"\r\n"
               << "assign letter=" << static_cast<char>(data_ltr) << "\r\n";
        } else {
            ss << "create partition primary\r\n"
               << "format fs=fat32 quick label=\"GHAZAL_BOOT\"\r\n"
               << "active\r\n"
               << "assign letter=" << static_cast<char>(boot_ltr) << "\r\n";
        }
        auto dr = run_diskpart_script(ss.str());
        if (dr.exit_code != 0) {
            // Win7 removable drives reject 2nd partition: retry single FAT32 partition cleanly
            if (make_split) {
                usb_log(log_cb, "Multi-partition USB not supported on this host; falling back to single FAT32 Boot USB...");
                std::ostringstream ss2;
                ss2 << "select disk " << usb->disk_index << "\r\n"
                    << "clean\r\n"
                    << "convert mbr\r\n"
                    << "create partition primary\r\n"
                    << "format fs=fat32 quick label=\"GHAZAL_BOOT\"\r\n"
                    << "active\r\n"
                    << "assign letter=" << static_cast<char>(boot_ltr) << "\r\n";
                dr = run_diskpart_script(ss2.str());
            }
            if (dr.exit_code != 0) {
                err_out = "Diskpart USB formatting failed: " + dr.output;
                return false;
            }
        }
    }

    if (cancel_flag.load()) { err_out = "Cancelled."; return false; }

    std::wstring boot_root = std::wstring(1, boot_ltr) + L":\\";
    CreateDirectoryW((boot_root + L"sources").c_str(), nullptr);
    CreateDirectoryW((boot_root + L"Boot").c_str(), nullptr);

    usb_log(log_cb, "Installing UEFI + Legacy BIOS boot files onto USB...");
    auto bc = run_hidden_cmd(L"bcdboot.exe C:\\Windows /s " + std::wstring(1, boot_ltr) + L": /f ALL");
    if (bc.exit_code != 0) {
        err_out = "bcdboot /f ALL failed: " + bc.output;
        return false;
    }

    run_hidden_cmd(L"bootsect.exe /nt60 " + std::wstring(1, boot_ltr) + L": /force /mbr");

    std::wstring usb_sdi = boot_root + L"Boot\\boot.sdi";
    if (!CopyFileW(sdi_src.c_str(), usb_sdi.c_str(), FALSE)) {
        err_out = "Failed copying boot.sdi: " + win32_error_text(GetLastError());
        return false;
    }

    std::wstring usb_wim = boot_root + L"sources\\boot.wim";
    usb_log(log_cb, "Copying WinPE image (" + to_utf8(wim_src) + ")...");
    if (!CopyFileW(wim_src.c_str(), usb_wim.c_str(), FALSE)) {
        err_out = "Failed copying WinPE/WinRE WIM (ensure running as Administrator): " + win32_error_text(GetLastError());
        return false;
    }
    SetFileAttributesW(usb_wim.c_str(), FILE_ATTRIBUTE_NORMAL);

    // Patch BOTH Legacy (/Boot/BCD) and UEFI (/EFI/Microsoft/Boot/BCD) stores to boot boot.wim
    if (!configure_winpe_bcd_store(boot_root + L"Boot\\BCD", log_cb, err_out)) return false;
    if (file_exists_w(boot_root + L"EFI\\Microsoft\\Boot\\BCD")) {
        if (!configure_winpe_bcd_store(boot_root + L"EFI\\Microsoft\\Boot\\BCD", log_cb, err_out)) return false;
    }

    if (cancel_flag.load()) { err_out = "Cancelled."; return false; }

    // Mount boot.wim via DISM and inject GhazalAuto_Cloner.exe + auto-launch winpeshl.ini
    wchar_t temp_dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp_dir);
    std::wstring mnt_dir = std::wstring(temp_dir) + L"ghazal_winpe_mnt";
    CreateDirectoryW(mnt_dir.c_str(), nullptr);

    usb_log(log_cb, "Mounting boot.wim with DISM and injecting GHAZAL AUTO Cloner...");
    auto dm = run_hidden_cmd(
        L"dism.exe /Mount-Wim /WimFile:\"" + usb_wim + L"\" /Index:1 /MountDir:\"" + mnt_dir + L"\"");
    if (dm.exit_code != 0) {
        RemoveDirectoryW(mnt_dir.c_str());
        err_out = "DISM /Mount-Wim failed: " + dm.output;
        return false;
    }

    wchar_t self_exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self_exe, MAX_PATH);
    std::wstring target_exe = mnt_dir + L"\\Windows\\System32\\GhazalAuto_Cloner.exe";
    BOOL copied_exe = CopyFileW(self_exe, target_exe.c_str(), FALSE);

    std::wstring ini_path = mnt_dir + L"\\Windows\\System32\\winpeshl.ini";
    HANDLE hini = CreateFileW(ini_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hini != INVALID_HANDLE_VALUE) {
        const char* ini_txt = "[LaunchApps]\r\n%SYSTEMROOT%\\System32\\GhazalAuto_Cloner.exe\r\n";
        DWORD w = 0;
        WriteFile(hini, ini_txt, static_cast<DWORD>(std::strlen(ini_txt)), &w, nullptr);
        CloseHandle(hini);
    }

    usb_log(log_cb, "Committing changes and unmounting boot.wim...");
    auto du = run_hidden_cmd(
        L"dism.exe /Unmount-Wim /MountDir:\"" + mnt_dir + L"\" " +
        (copied_exe ? L"/Commit" : L"/Discard"));
    RemoveDirectoryW(mnt_dir.c_str());
    if (!copied_exe) {
        err_out = "Failed copying GhazalAuto_Cloner.exe into mounted WinPE.";
        return false;
    }
    if (du.exit_code != 0) {
        err_out = "DISM /Unmount-Wim failed: " + du.output;
        return false;
    }

    usb_log(log_cb, "Dual-Boot Rescue USB (Legacy BIOS + UEFI x64) is ready!");
    return true;
}

}  // namespace ghazal
#endif
