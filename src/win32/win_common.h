#pragma once
#ifdef _WIN32

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>

namespace ghazal {

std::wstring to_wide(const std::string& utf8);
std::string to_utf8(const std::wstring& wide);

std::string format_bytes(uint64_t bytes);
std::string format_speed(double bytes_per_sec);
std::string format_eta(double seconds_rem);
std::string win32_error_text(DWORD err);

bool is_running_in_winpe();
bool is_process_elevated();
bool enable_privilege(const wchar_t* priv_name);
void enable_backup_privileges();

struct CmdResult {
    DWORD exit_code = 1;
    std::string output;
};

CmdResult run_hidden_cmd(const std::wstring& command_line, uint32_t timeout_ms = 600000);
CmdResult run_diskpart_script(const std::string& script_text, uint32_t timeout_ms = 300000);

}  // namespace ghazal
#endif
