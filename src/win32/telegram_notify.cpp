#ifdef _WIN32
#include "win32/win_common.h"
#include "win32/telegram_notify.h"
#include <winhttp.h>
#include <cstdio>

namespace ghazal {
namespace {

std::string url_encode(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out.append(buf);
        }
    }
    return out;
}

}  // namespace

bool send_telegram_message(
    const std::string& bot_token,
    const std::string& chat_id,
    const std::string& text_utf8) {
    if (bot_token.empty() || chat_id.empty() || text_utf8.empty()) return false;

    HINTERNET hSession = WinHttpOpen(L"GhazalAutoCloner/1.0",
                                     WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    HINTERNET hConnect = WinHttpConnect(hSession, L"api.telegram.org",
                                        INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::wstring path = L"/bot" + to_wide(bot_token) + L"/sendMessage";
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", path.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    bool ok = false;
    if (hRequest) {
        std::string body = "chat_id=" + url_encode(chat_id) + "&text=" + url_encode(text_utf8);
        const wchar_t* hdrs = L"Content-Type: application/x-www-form-urlencoded\r\n";
        if (WinHttpSendRequest(hRequest, hdrs, static_cast<DWORD>(wcslen(hdrs)),
                               body.data(), static_cast<DWORD>(body.size()),
                               static_cast<DWORD>(body.size()), 0) &&
            WinHttpReceiveResponse(hRequest, nullptr)) {
            DWORD status = 0, sz = sizeof(status);
            WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
            ok = (status >= 200 && status < 300);
        }
        WinHttpCloseHandle(hRequest);
    }
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

}  // namespace ghazal
#endif
