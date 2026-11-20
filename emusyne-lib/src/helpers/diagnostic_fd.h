#pragma once
#include <cstdarg>
#include <cstdio>
#if defined(_WIN32)
#include <cerrno>
#include <climits>
#include <io.h>
#include <vector>
inline int emusyne_dprintf(int fd, const char *format, ...) {
    va_list args, measure;
    va_start(args, format);
    va_copy(measure, args);
    const int length = std::vsnprintf(nullptr, 0, format, measure);
    va_end(measure);
    if (length < 0) { va_end(args); return -1; }
    std::vector<char> text(static_cast<size_t>(length) + 1);
    std::vsnprintf(text.data(), text.size(), format, args);
    va_end(args);
    int written = 0;
    while (written < length) {
        const int count = _write(fd, text.data() + written, static_cast<unsigned>(length - written));
        if (count <= 0) return -1;
        written += count;
    }
    return written;
}
#else
#define emusyne_dprintf dprintf
#endif
