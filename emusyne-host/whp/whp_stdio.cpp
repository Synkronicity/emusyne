#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "../resident/host_service_ids.h"
#include "whp_runtime.h"
#include "whp_imports.h"
#include <cstdio>
#include <cstdarg>
#include <cstring>
namespace {
constexpr unsigned service = host_memory::service_id::stdio;
FILE *(*host_open)(const char *, const char *);
int (*host_close)(FILE *);
int (*host_flush)(FILE *);
int (*host_fdwrite)(int, const void *, unsigned);
size_t (*host_write)(const void *, size_t, size_t, FILE *);
struct request {
    FILE *stream{};
    const char *format{};
    va_list arguments;
    const void *data{};
    size_t size{}, count{}, written{};
    int formatted{}, descriptor{-1};
    bool descriptor_write{};
    unsigned operation{};
    const char *mode{};
    FILE *opened{};
};
bool resolve() {
    host_write = reinterpret_cast<decltype(host_write)>(
        GetProcAddress(GetModuleHandleW(L"ucrtbase.dll"), "fwrite"));
    host_fdwrite = reinterpret_cast<decltype(host_fdwrite)>(
        GetProcAddress(GetModuleHandleW(L"ucrtbase.dll"), "_write"));
    const auto crt = GetModuleHandleW(L"ucrtbase.dll");
    host_open = reinterpret_cast<decltype(host_open)>(GetProcAddress(crt, "fopen"));
    host_close = reinterpret_cast<decltype(host_close)>(GetProcAddress(crt, "fclose"));
    host_flush = reinterpret_cast<decltype(host_flush)>(GetProcAddress(crt, "fflush"));
    return host_write && host_fdwrite && host_open && host_close && host_flush;
}

int invoke(void *, void *pointer) noexcept {
    auto &r = *static_cast<request *>(pointer);
    if (r.operation == 1) r.opened = host_open(static_cast<const char *>(r.data), r.mode);
    else if (r.operation == 2) r.formatted = host_close(r.stream);
    else if (r.operation == 3) r.formatted = host_flush(r.stream);
    else if (r.descriptor_write) r.formatted = host_fdwrite(r.descriptor, r.data, static_cast<unsigned>(r.size));
    else if (r.format) r.formatted = std::vfprintf(r.stream, r.format, r.arguments);
    else r.written = host_write(r.data, r.size, r.count, r.stream);
    return 0;
}

FILE *resident_open(const char *path, const char *mode) {
    if (!whp::resident()) return host_open(path, mode);
    request r{};
    r.operation = 1; r.data = path; r.mode = mode;
    return whp::call_host_service(service, &r) == 0 ? r.opened : nullptr;
}

int resident_close(FILE *stream) {
    if (!whp::resident()) return host_close(stream);
    request r{};
    r.operation = 2; r.stream = stream;
    return whp::call_host_service(service, &r) == 0 ? r.formatted : EOF;
}

int resident_flush(FILE *stream) {
    if (!whp::resident()) return host_flush(stream);
    request r{};
    r.operation = 3; r.stream = stream;
    return whp::call_host_service(service, &r) == 0 ? r.formatted : EOF;
}

int resident_fdwrite(int fd, const void *data, unsigned size) {
    if (!whp::resident()) return host_fdwrite(fd, data, size);
    request r{};
    r.descriptor_write = true;
    r.descriptor = fd; r.data = data; r.size = size;
    return whp::call_host_service(service, &r) == 0 ? r.formatted : -1;
}

int formatted(FILE *stream, const char *format, va_list arguments) {
    if (!whp::resident()) return std::vfprintf(stream, format, arguments);
    request r{};
    r.stream = stream;
    r.format = format;
    va_copy(r.arguments, arguments);
    const int status = whp::call_host_service(service, &r);
    va_end(r.arguments);
    return status == 0 ? r.formatted : -1;
}
}

namespace whp {
bool install_stdio_service() {
    return resolve() && set_host_service(service, {nullptr, sizeof(request), &invoke}) &&
        redirect_import("_write", reinterpret_cast<void *>(&resident_fdwrite)) &&
        redirect_import("fopen", reinterpret_cast<void *>(&resident_open)) &&
        redirect_import("fclose", reinterpret_cast<void *>(&resident_close)) &&
        redirect_import("fflush", reinterpret_cast<void *>(&resident_flush));
}
}

extern "C" int fprintf(FILE *stream, const char *format, ...) {
    va_list args;
    va_start(args, format);
    const int result = formatted(stream, format, args);
    va_end(args);
    return result;
}

extern "C" int printf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    const int result = formatted(stdout, format, args);
    va_end(args);
    return result;
}

extern "C" size_t fwrite(const void *data, size_t size, size_t count, FILE *stream) {
    if (!whp::resident()) {
        if (!host_write && !resolve()) return 0;
        return host_write(data, size, count, stream);
    }
    request r{};
    r.stream = stream; r.data = data; r.size = size; r.count = count;
    return whp::call_host_service(service, &r) == 0 ? r.written : 0;
}

extern "C" int fputc(int value, FILE *stream) {
    const unsigned char byte = static_cast<unsigned char>(value);
    return fwrite(&byte, 1, 1, stream) == 1 ? byte : EOF;
}

extern "C" int fputs(const char *text, FILE *stream) {
    const size_t bytes = std::strlen(text);
    return fwrite(text, 1, bytes, stream) == bytes ? 0 : EOF;
}

extern "C" int puts(const char *text) {
    return fputs(text, stdout) != EOF && fputc('\n', stdout) != EOF ? 0 : EOF;
}
