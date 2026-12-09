#pragma once

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>

namespace sf {

inline std::wstring utf8_to_wide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

inline std::string wide_to_utf8(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

// Texto vindo de arquivos de terceiros (appmanifest, VDF, INI) nem sempre é UTF-8: ferramentas antigas gravam em
// Latin-1/Windows-1252. Bytes inválidos fazem o nlohmann::json lançar ao gravar. Aqui o texto inválido é lido como
// Windows-1252 e reescrito em UTF-8 (UTF-8 válido passa intacto).
inline std::string ensure_valid_utf8(std::string s) {
    if (s.empty()) return s;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0) > 0) {
        return s;
    }
    const int n = MultiByteToWideChar(1252, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(1252, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return wide_to_utf8(w);
}

inline void safe_wcscpy(wchar_t* dst, size_t dstCount, std::wstring_view src) {
    if (!dst || dstCount == 0) return;
    const size_t n = std::min(src.size(), dstCount - 1);
    if (n > 0) {
        std::wmemcpy(dst, src.data(), n);
    }
    dst[n] = L'\0';
}

inline std::string format_win32_error(DWORD err) {
    if (err == 0) return "OK (0)";
    LPWSTR buf = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD len = FormatMessageW(flags, nullptr, err, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::string msg;
    if (len > 0 && buf) {
        std::wstring ws(buf, len);
        while (!ws.empty() && (ws.back() == L'\r' || ws.back() == L'\n' || ws.back() == L' ')) {
            ws.pop_back();
        }
        msg = wide_to_utf8(ws);
        LocalFree(buf);
    }
    std::ostringstream oss;
    oss << "Win32(" << err << ")";
    if (!msg.empty()) oss << ": " << msg;
    return oss.str();
}

inline std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

inline std::wstring to_lower_wide(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& c : out) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return out;
}

}  // namespace sf
