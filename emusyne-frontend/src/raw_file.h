#pragma once
#include <algorithm>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "helpers/int.h"

// A file read at offsets, from any number of threads at once.
class raw_file {
public:
    raw_file() = default;
    raw_file(const raw_file &) = delete;
    raw_file &operator=(const raw_file &) = delete;
    ~raw_file() { close(); }
#if defined(_WIN32)
    bool open(const char *path) {
        close();
        HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                               nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        handle = h;
        LARGE_INTEGER bytes{};
        if (!GetFileSizeEx(h, &bytes)) { close(); return false; }
        length = static_cast<u64>(bytes.QuadPart);
        return true;
    }
    bool read(u64 offset, void *out, u64 bytes) const {
        if (!handle) return false;
        auto *at = static_cast<u8 *>(out);
        while (bytes) {
            // A synchronous handle reads at the OVERLAPPED's offset.
            OVERLAPPED where{};
            where.Offset = DWORD(offset);
            where.OffsetHigh = DWORD(offset >> 32);
            DWORD got = 0;
            if (!ReadFile(static_cast<HANDLE>(handle), at, DWORD(std::min<u64>(bytes, 1u << 30)), &got, &where) || !got)
                return false;
            at += got; offset += got; bytes -= got;
        }
        return true;
    }
    void low_priority() const {
        if (!handle) return;
        FILE_IO_PRIORITY_HINT_INFO hint{};
        hint.PriorityHint = IoPriorityHintLow;
        SetFileInformationByHandle(static_cast<HANDLE>(handle), FileIoPriorityHintInfo, &hint, sizeof hint);
    }
    void close() {
        if (handle) CloseHandle(static_cast<HANDLE>(handle));
        handle = nullptr;
    }
#else
    bool open(const char *path) {
        close();
        fd = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        struct stat st{};
        if (fstat(fd, &st) != 0) { close(); return false; }
        length = static_cast<u64>(st.st_size);
        return true;
    }
    bool read(u64 offset, void *out, u64 bytes) const {
        if (fd < 0) return false;
        auto *at = static_cast<u8 *>(out);
        while (bytes) {
            const ssize_t got = ::pread(fd, at, static_cast<size_t>(std::min<u64>(bytes, 1u << 30)), static_cast<off_t>(offset));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            at += got; offset += static_cast<u64>(got); bytes -= static_cast<u64>(got);
        }
        return true;
    }
    void low_priority() const {}
    void close() {
        if (fd >= 0) ::close(fd);
        fd = -1;
    }
#endif
    [[nodiscard]] u64 size() const { return length; }

private:
#if defined(_WIN32)
    void *handle{};
#else
    i32 fd{-1};
#endif
    u64 length{};
};
