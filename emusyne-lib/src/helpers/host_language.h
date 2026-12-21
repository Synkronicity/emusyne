#pragma once

// The host user's preferred language as an ISO 639-1 code ("en", "ja", ...): macOS's preferred
// languages, Windows' user locale, else LC_ALL, LC_MESSAGES or LANG. False where none is known.
bool query_host_language(char (&code)[3]);
