#include "legacy_text.h"

#if defined(_WIN32)
#include <windows.h>
#endif

#include <cstdlib>

namespace legacy_text {

bool is_utf8(std::string_view text) {
    const auto *s = reinterpret_cast<const unsigned char *>(text.data());
    const size_t n = text.size();
    for (size_t i = 0; i < n;) {
        const unsigned c = s[i];
        if (c < 0x80) { ++i; continue; }
        size_t more;
        unsigned code;
        if (c >= 0xC2 && c <= 0xDF) { more = 1; code = c & 0x1F; }
        else if (c >= 0xE0 && c <= 0xEF) { more = 2; code = c & 0x0F; }
        else if (c >= 0xF0 && c <= 0xF4) { more = 3; code = c & 0x07; }
        else return false;
        if (i + more >= n) return false;
        for (size_t k = 1; k <= more; ++k) {
            const unsigned t = s[i + k];
            if ((t & 0xC0) != 0x80) return false;
            code = (code << 6) | (t & 0x3F);
        }
        // Overlong forms, UTF-16 surrogates and code points past U+10FFFF are not UTF-8.
        if ((more == 2 && code < 0x800) || (more == 3 && code < 0x10000) || code > 0x10FFFF ||
            (code >= 0xD800 && code <= 0xDFFF))
            return false;
        i += more + 1;
    }
    return true;
}

#if defined(_WIN32)

bool process_is_utf8() { return GetACP() == CP_UTF8; }

unsigned system_ansi_code_page() {
    static const unsigned code_page = [] {
        wchar_t text[16]{};
        DWORD size = sizeof text;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Nls\\CodePage", L"ACP",
                         RRF_RT_REG_SZ, nullptr, text, &size) != ERROR_SUCCESS)
            return 0u;
        return static_cast<unsigned>(std::wcstoul(text, nullptr, 10));
    }();
    return code_page;
}

static std::wstring widen(UINT code_page, DWORD flags, std::string_view text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(code_page, flags, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring wide(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(code_page, flags, text.data(), static_cast<int>(text.size()), wide.data(), n);
    return wide;
}

std::string to_utf8(std::string_view text) {
    if (!process_is_utf8() || is_utf8(text)) return std::string(text);
    const unsigned code_page = system_ansi_code_page();
    if (!code_page || code_page == CP_UTF8) return std::string(text);
    const std::wstring wide = widen(code_page, 0, text);
    if (wide.empty()) return std::string(text);
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr,
                                      nullptr);
    if (n <= 0) return std::string(text);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string to_ansi(std::string_view text) {
    if (!process_is_utf8()) return {};
    bool ascii = true;
    for (const char c : text) ascii = ascii && static_cast<unsigned char>(c) < 0x80;
    if (ascii) return {};
    const unsigned code_page = system_ansi_code_page();
    if (!code_page || code_page == CP_UTF8) return {};
    const std::wstring wide = widen(CP_UTF8, MB_ERR_INVALID_CHARS, text);
    if (wide.empty()) return {};
    BOOL lost = FALSE;
    const int n = WideCharToMultiByte(code_page, WC_NO_BEST_FIT_CHARS, wide.data(), static_cast<int>(wide.size()),
                                      nullptr, 0, nullptr, &lost);
    if (n <= 0 || lost) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(code_page, WC_NO_BEST_FIT_CHARS, wide.data(), static_cast<int>(wide.size()), out.data(), n,
                        nullptr, &lost);
    return lost ? std::string() : out;
}

std::string as_zip_writer_named(std::string_view text) {
    const std::string ansi = to_ansi(text);
    if (ansi.empty()) return {};
    const std::wstring wide = widen(CP_UTF8, 0, ansi);
    if (wide.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr,
                                      nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), n, nullptr, nullptr);
    return out == text ? std::string() : out;
}

#else

bool process_is_utf8() { return true; }
unsigned system_ansi_code_page() { return 0; }
std::string to_utf8(std::string_view text) { return std::string(text); }
std::string to_ansi(std::string_view) { return {}; }
std::string as_zip_writer_named(std::string_view) { return {}; }

#endif

} // namespace legacy_text
