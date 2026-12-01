#ifdef _WIN32
#include "win32/win_common.h"
#include "ui/main_window.h"
#include "win32/disk_enum.h"
#include "win32/pipeline_engine.h"
#include "win32/rescue_usb.h"

#include <shellapi.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

int run_cli(int argc, wchar_t** argv) {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stdout);
        freopen_s(&fp, "CONOUT$", "w", stderr);
    }

    auto has_arg = [&](const wchar_t* flag) {
        for (int i = 1; i < argc; ++i) {
            if (_wcsicmp(argv[i], flag) == 0) return true;
        }
        return false;
    };
    auto get_arg = [&](const wchar_t* flag, std::wstring def = L"") -> std::wstring {
        for (int i = 1; i + 1 < argc; ++i) {
            if (_wcsicmp(argv[i], flag) == 0) return argv[i + 1];
        }
        return def;
    };

    if (has_arg(L"--list")) {
        std::vector<ghazal::WinDiskInfo> disks;
        ghazal::enumerate_physical_disks(disks);
        for (const auto& d : disks) {
            std::cout << "Disk " << d.disk_index << " | " << d.model
                      << " | " << ghazal::format_bytes(d.size_bytes)
                      << " | " << d.bus_type_name << "\n";
        }
        return 0;
    }

    std::atomic<bool> cancel{false};
    auto log_fn = [](const std::string& s) { std::cout << "[GHAZAL] " << s << "\n"; };
    auto prog_fn = [](const ghazal::LiveProgress& p) {
        if (p.bytes_total > 0) {
            int pct = static_cast<int>((p.bytes_processed * 100ULL) / p.bytes_total);
            std::cout << "\r" << p.stage << ": " << pct << "% (" << ghazal::format_speed(p.speed_bps) << ")   " << std::flush;
        }
    };

    std::string err;
    if (has_arg(L"--backup")) {
        ghazal::BackupOptions opts;
        opts.source_disk_index = static_cast<uint32_t>(_wtoi(get_arg(L"--disk", L"0").c_str()));
        opts.output_file = get_arg(L"--out");
        opts.password = ghazal::to_utf8(get_arg(L"--pass"));
        opts.raw_sector_mode = has_arg(L"--raw");
        opts.verify_after_backup = has_arg(L"--verify-after");
        auto lvl = get_arg(L"--level", L"bal");
        if (lvl == L"none") opts.compression = ghazal::kCompressNone;
        else if (lvl == L"ufast") opts.compression = ghazal::kCompressZstdUltraFast;
        else if (lvl == L"fast") opts.compression = ghazal::kCompressZstdFast;
        else if (lvl == L"max") opts.compression = ghazal::kCompressZstdMax;
        else opts.compression = ghazal::kCompressZstdBal;
        bool ok = ghazal::backup_disk_to_gzimg(opts, cancel, prog_fn, log_fn, err);
        std::cout << "\n";
        if (!ok) { std::cerr << "ERROR: " << err << "\n"; return 2; }
        return 0;
    }

    if (has_arg(L"--verify")) {
        bool ok = ghazal::verify_gzimg_file(
            get_arg(L"--in"), ghazal::to_utf8(get_arg(L"--pass")),
            cancel, prog_fn, log_fn, err);
        std::cout << "\n";
        if (!ok) { std::cerr << "ERROR: " << err << "\n"; return 2; }
        return 0;
    }

    if (has_arg(L"--restore")) {
        ghazal::RestoreOptions opts;
        opts.input_file = get_arg(L"--in");
        opts.target_disk_index = static_cast<uint32_t>(_wtoi(get_arg(L"--target", L"1").c_str()));
        opts.password = ghazal::to_utf8(get_arg(L"--pass"));
        opts.auto_resize_os = !has_arg(L"--no-resize");
        opts.repair_boot = !has_arg(L"--no-bootfix");
        bool ok = ghazal::restore_gzimg_to_disk(opts, cancel, prog_fn, log_fn, err);
        std::cout << "\n";
        if (!ok) { std::cerr << "ERROR: " << err << "\n"; return 2; }
        return 0;
    }

    if (has_arg(L"--clone")) {
        ghazal::CloneOptions opts;
        opts.source_disk_index = static_cast<uint32_t>(_wtoi(get_arg(L"--src", L"0").c_str()));
        opts.target_disk_index = static_cast<uint32_t>(_wtoi(get_arg(L"--dst", L"1").c_str()));
        opts.raw_sector_mode = has_arg(L"--raw");
        opts.auto_resize_os = !has_arg(L"--no-resize");
        opts.repair_boot = !has_arg(L"--no-bootfix");
        bool ok = ghazal::clone_disk_to_disk(opts, cancel, prog_fn, log_fn, err);
        std::cout << "\n";
        if (!ok) { std::cerr << "ERROR: " << err << "\n"; return 2; }
        return 0;
    }

    if (has_arg(L"--make-usb")) {
        ghazal::RescueUsbOptions opts;
        opts.target_usb_disk_index = static_cast<uint32_t>(_wtoi(get_arg(L"--disk", L"1").c_str()));
        opts.source_wim_path = get_arg(L"--wim");
        bool ok = ghazal::build_dual_rescue_usb(opts, cancel, log_fn, err);
        if (!ok) { std::cerr << "ERROR: " << err << "\n"; return 2; }
        return 0;
    }

    if (has_arg(L"--vhd-to-gzimg")) {
        ghazal::BackupOptions opts;
        opts.output_file = get_arg(L"--out");
        opts.password = ghazal::to_utf8(get_arg(L"--pass"));
        opts.raw_sector_mode = has_arg(L"--raw");
        opts.verify_after_backup = has_arg(L"--verify-after");
        auto lvl = get_arg(L"--level", L"bal");
        if (lvl == L"none") opts.compression = ghazal::kCompressNone;
        else if (lvl == L"ufast") opts.compression = ghazal::kCompressZstdUltraFast;
        else if (lvl == L"fast") opts.compression = ghazal::kCompressZstdFast;
        else if (lvl == L"max") opts.compression = ghazal::kCompressZstdMax;
        else opts.compression = ghazal::kCompressZstdBal;
        bool ok = ghazal::convert_vhd_to_gzimg(get_arg(L"--in"), opts, cancel, prog_fn, log_fn, err);
        std::cout << "\n";
        if (!ok) { std::cerr << "ERROR: " << err << "\n"; return 2; }
        return 0;
    }

    if (has_arg(L"--vhd-to-disk")) {
        ghazal::CloneOptions opts;
        opts.target_disk_index = static_cast<uint32_t>(_wtoi(get_arg(L"--dst", L"1").c_str()));
        opts.raw_sector_mode = has_arg(L"--raw");
        opts.auto_resize_os = !has_arg(L"--no-resize");
        opts.repair_boot = !has_arg(L"--no-bootfix");
        bool ok = ghazal::clone_vhd_to_disk(get_arg(L"--in"), opts, cancel, prog_fn, log_fn, err);
        std::cout << "\n";
        if (!ok) { std::cerr << "ERROR: " << err << "\n"; return 2; }
        return 0;
    }

    std::cout << "Usage: GhazalAuto_Cloner.exe [--list | --backup | --verify | --restore | --clone | --make-usb | --vhd-to-gzimg | --vhd-to-disk]\n";
    return 1;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1) {
        int rc = run_cli(argc, argv);
        LocalFree(argv);
        return rc;
    }
    if (argv) LocalFree(argv);
    return ghazal::run_main_window(hInst, nCmdShow);
}
#endif
