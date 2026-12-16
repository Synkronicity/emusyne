#pragma once

#include <string>
#include <string_view>

// Windows: text an older build stored in the ANSI code page (paths from its arguments and environment), read by a
// build whose process code page is UTF-8 (the application manifest's activeCodePage). Elsewhere, and on a Windows
// that ignores the manifest, text stays as it is.
namespace legacy_text {

bool is_utf8(std::string_view text);

// Whether this process's ANSI code page is UTF-8.
bool process_is_utf8();

// The system's ANSI code page (GetACP answers 65001 under the manifest); 0 where it cannot be read.
unsigned system_ansi_code_page();

// Text that is not UTF-8, converted from the system's ANSI code page; UTF-8 (and ASCII) as it is. Never throws.
std::string to_utf8(std::string_view text);

// UTF-8 text with letters outside ASCII, in the system's ANSI code page when every letter has a place there;
// empty when it is ASCII, when a letter has none, or when the process is not UTF-8.
std::string to_ansi(std::string_view text);

// The name a file got from a zip writer that took UTF-8 names (miniz on Windows) when it was handed this UTF-8 name
// in the ANSI code page: each byte that is not UTF-8 there became U+FFFD. Empty when that name is this one.
std::string as_zip_writer_named(std::string_view text);

} // namespace legacy_text
