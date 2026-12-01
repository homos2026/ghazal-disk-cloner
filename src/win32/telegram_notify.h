#pragma once
#ifdef _WIN32
#include <string>

namespace ghazal {

/// Sends an HTTPS Telegram Bot message via WinHTTP (best-effort, non-blocking error).
bool send_telegram_message(
    const std::string& bot_token,
    const std::string& chat_id,
    const std::string& text_utf8);

}  // namespace ghazal
#endif
