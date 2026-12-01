#ifdef _WIN32
#include "win32/win_common.h"
#include <cstdio>
#include <sstream>
#include <vector>

namespace ghazal {

std::wstring to_wide(const std::string& utf8) {
    if (utf8.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

std::string to_utf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string format_bytes(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(bytes);
    int idx = 0;
    while (v >= 1024.0 && idx < 4) {
        v /= 1024.0;
        ++idx;
    }
    char buf[64];
    if (idx == 0) {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f %s", v, units[idx]);
    }
    return buf;
}

std::string format_speed(double bytes_per_sec) {
    if (bytes_per_sec <= 0.0) return "0.0 MB/s";
    double mb = bytes_per_sec / (1024.0 * 1024.0);
    char buf[64];
    if (mb >= 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.2f GB/s", mb / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f MB/s", mb);
    }
    return buf;
}

std::string format_eta(double seconds_rem) {
    if (seconds_rem < 0.0 || seconds_rem > 86400.0 * 7) return "--:--";
    uint64_t s = static_cast<uint64_t>(seconds_rem);
    uint64_t h = s / 3600ULL;
    uint64_t m = (s % 3600ULL) / 60ULL;
    uint64_t sec = s % 60ULL;
    char buf[32];
    if (h > 0) {
        std::snprintf(buf, sizeof(buf), "%02llu:%02llu:%02llu",
                      static_cast<unsigned long long>(h),
                      static_cast<unsigned long long>(m),
                      static_cast<unsigned long long>(sec));
    } else {
        std::snprintf(buf, sizeof(buf), "%02llu:%02llu",
                      static_cast<unsigned long long>(m),
                      static_cast<unsigned long long>(sec));
    }
    return buf;
}

std::string win32_error_text(DWORD err) {
    LPWSTR msg = nullptr;
    DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
    std::string res;
    if (len > 0 && msg) {
        res = to_utf8(std::wstring(msg, len));
        while (!res.empty() && (res.back() == '\r' || res.back() == '\n' || res.back() == ' ')) {
            res.pop_back();
        }
        LocalFree(msg);
    } else {
        res = "Win32 error " + std::to_string(err);
    }
    return res;
}

bool is_running_in_winpe() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Control\\MiniNT",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        RegCloseKey(hKey);
        return true;
    }
    return false;
}

bool is_process_elevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elev{};
    DWORD sz = sizeof(elev);
    bool ok = GetTokenInformation(token, TokenElevation, &elev, sz, &sz) && elev.TokenIsElevated != 0;
    CloseHandle(token);
    return ok;
}

bool enable_privilege(const wchar_t* priv_name) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return false;
    }
    LUID luid{};
    if (!LookupPrivilegeValueW(nullptr, priv_name, &luid)) {
        CloseHandle(token);
        return false;
    }
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    BOOL ok = AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    DWORD err = GetLastError();
    CloseHandle(token);
    return ok && err == ERROR_SUCCESS;
}

void enable_backup_privileges() {
    enable_privilege(SE_BACKUP_NAME);
    enable_privilege(SE_RESTORE_NAME);
    enable_privilege(SE_MANAGE_VOLUME_NAME);
    enable_privilege(SE_SECURITY_NAME);
}

CmdResult run_hidden_cmd(const std::wstring& command_line, uint32_t timeout_ms) {
    CmdResult res;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read_pipe = nullptr, write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        res.output = win32_error_text(GetLastError());
        return res;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = write_pipe;
    si.hStdError = write_pipe;

    std::wstring cmd = command_line;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        res.output = win32_error_text(GetLastError());
        CloseHandle(write_pipe);
        CloseHandle(read_pipe);
        return res;
    }
    CloseHandle(write_pipe);

    char buf[4096];
    DWORD bytes_read = 0;
    while (ReadFile(read_pipe, buf, sizeof(buf), &bytes_read, nullptr) && bytes_read > 0) {
        res.output.append(buf, bytes_read);
    }
    CloseHandle(read_pipe);

    WaitForSingleObject(pi.hProcess, timeout_ms);
    GetExitCodeProcess(pi.hProcess, &res.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return res;
}

CmdResult run_diskpart_script(const std::string& script_text, uint32_t timeout_ms) {
    wchar_t temp_dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp_dir);
    wchar_t temp_file[MAX_PATH]{};
    GetTempFileNameW(temp_dir, L"gzd", 0, temp_file);

    HANDLE h = CreateFileW(temp_file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return {1, win32_error_text(GetLastError())};
    }
    DWORD written = 0;
    WriteFile(h, script_text.data(), static_cast<DWORD>(script_text.size()), &written, nullptr);
    CloseHandle(h);

    std::wstring cmd = L"diskpart.exe /s \"" + std::wstring(temp_file) + L"\"";
    CmdResult res = run_hidden_cmd(cmd, timeout_ms);
    DeleteFileW(temp_file);
    return res;
}

}  // namespace ghazal
#endif
