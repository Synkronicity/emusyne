#include "qcow2_host.h"
#include "helpers/machine_nvram.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include "miniz_tinfl.h"
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/mount.h>
#endif
#endif

namespace qcow2_host {
namespace {

std::filesystem::path native_path(const std::string &path) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(path.data()), path.size()));
}

std::string utf8_path(const std::filesystem::path &path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}

#if defined(_WIN32)
std::string last_error_text() {
    char text[256]{};
    const DWORD code = GetLastError();
    if (!FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, text,
                        sizeof text, nullptr))
        return "error " + std::to_string(code);
    std::string message = text;
    while (!message.empty() && (message.back() == '\n' || message.back() == '\r' || message.back() == '.'))
        message.pop_back();
    return message;
}

// Freed ranges become sparse once the file is marked sparse.
struct host_file final : qcow2::file_io {
    HANDLE handle{INVALID_HANDLE_VALUE};
    bool sparse{};
    ~host_file() override {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }

    bool read_at(u64 offset, std::span<u8> out) override {
        u8 *at = out.data();
        u64 left = out.size();
        while (left) {
            OVERLAPPED where{};
            where.Offset = static_cast<DWORD>(offset);
            where.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD got = 0;
            if (!ReadFile(handle, at, static_cast<DWORD>(std::min<u64>(left, 1u << 30)), &got, &where) || !got)
                return false;
            at += got; offset += got; left -= got;
        }
        return true;
    }

    bool write_at(u64 offset, std::span<const u8> in) override {
        const u8 *at = in.data();
        u64 left = in.size();
        while (left) {
            OVERLAPPED where{};
            where.Offset = static_cast<DWORD>(offset);
            where.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD put = 0;
            if (!WriteFile(handle, at, static_cast<DWORD>(std::min<u64>(left, 1u << 30)), &put, &where) || !put)
                return false;
            at += put; offset += put; left -= put;
        }
        return true;
    }

    bool flush() override { return FlushFileBuffers(handle) != 0; }
    u64 size() const override {
        LARGE_INTEGER bytes{};
        return GetFileSizeEx(handle, &bytes) ? static_cast<u64>(bytes.QuadPart) : 0;
    }

    bool set_size(u64 bytes) override {
        FILE_END_OF_FILE_INFO end{};
        end.EndOfFile.QuadPart = static_cast<LONGLONG>(bytes);
        return SetFileInformationByHandle(handle, FileEndOfFileInfo, &end, sizeof end) != 0;
    }

    bool punch_hole(u64 offset, u64 bytes) override {
        DWORD returned = 0;
        if (!sparse) {
            FILE_SET_SPARSE_BUFFER set{};
            set.SetSparse = TRUE;
            sparse = DeviceIoControl(handle, FSCTL_SET_SPARSE, &set, sizeof set, nullptr, 0, &returned, nullptr) != 0;
        }
        if (sparse) {
            FILE_ZERO_DATA_INFORMATION zero{};
            zero.FileOffset.QuadPart = static_cast<LONGLONG>(offset);
            zero.BeyondFinalZero.QuadPart = static_cast<LONGLONG>(offset + bytes);
            DeviceIoControl(handle, FSCTL_SET_ZERO_DATA, &zero, sizeof zero, nullptr, 0, &returned, nullptr);
        }
        return true;
    }
};

// xemu's Windows builds open an image sharing reading only and take no byte locks: QEMU's
// file-win32 refuses locking=on.
std::unique_ptr<qcow2::file_io> open_host(const std::string &path, bool writable, bool force_share,
                                          std::string &error, bool &in_use) {
    const std::filesystem::path native = native_path(path);
    const DWORD sharing = FILE_SHARE_READ | (force_share && !writable ? FILE_SHARE_WRITE : 0);
    HANDLE handle = CreateFileW(native.c_str(), GENERIC_READ | (writable ? GENERIC_WRITE : 0), sharing, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        in_use = code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION;
        error = last_error_text();
        return nullptr;
    }
    auto file = std::make_unique<host_file>();
    file->handle = handle;
    return file;
}

std::unique_ptr<qcow2::file_io> create_host(const std::string &path, std::string &error) {
    HANDLE handle = CreateFileW(native_path(path).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        error = last_error_text();
        return nullptr;
    }
    auto file = std::make_unique<host_file>();
    file->handle = handle;
    return file;
}

// MOVEFILE_WRITE_THROUGH returns once the rename is on the disk.
bool rename_new(const std::string &from, const std::string &to, std::string &error) {
    if (MoveFileExW(native_path(from).c_str(), native_path(to).c_str(), MOVEFILE_WRITE_THROUGH)) return true;
    error = last_error_text();
    return false;
}

bool write_new(const std::string &path, std::span<const u8> bytes, std::string &error) {
    HANDLE handle = CreateFileW(native_path(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        error = last_error_text();
        return false;
    }
    DWORD put = 0;
    const bool written = WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &put, nullptr) &&
                         put == bytes.size() && FlushFileBuffers(handle);
    if (!written) error = last_error_text();
    CloseHandle(handle);
    return written;
}

bool map_existing(const std::string &path, u64 bytes, mapped_nvram &out, std::string &error) {
    HANDLE file = CreateFileW(native_path(path).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = last_error_text();
        return false;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || static_cast<u64>(size.QuadPart) != bytes) {
        error = "it is " + std::to_string(size.QuadPart) + " bytes, not " + std::to_string(bytes);
        CloseHandle(file);
        return false;
    }
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    void *view = mapping ? MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(bytes)) : nullptr;
    if (!view) {
        error = last_error_text();
        if (mapping) CloseHandle(mapping);
        CloseHandle(file);
        return false;
    }
    out.file = file;
    out.mapping = mapping;
    out.bytes = static_cast<u8 *>(view);
    return true;
}
#else
// F_FULLFSYNC on macOS, where fsync leaves writes in the drive's cache and unordered;
// F_BARRIERFSYNC is fsync, then a barrier to the drive.
struct host_file final : qcow2::file_io {
    i32 fd{-1};
    ~host_file() override {
        if (fd >= 0) ::close(fd);
    }

    bool read_at(u64 offset, std::span<u8> out) override {
        u8 *at = out.data();
        u64 left = out.size();
        while (left) {
            const ssize_t got = ::pread(fd, at, static_cast<size_t>(std::min<u64>(left, 1u << 30)),
                                        static_cast<off_t>(offset));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            at += got; offset += static_cast<u64>(got); left -= static_cast<u64>(got);
        }
        return true;
    }

    bool write_at(u64 offset, std::span<const u8> in) override {
        const u8 *at = in.data();
        u64 left = in.size();
        while (left) {
            const ssize_t put = ::pwrite(fd, at, static_cast<size_t>(std::min<u64>(left, 1u << 30)),
                                         static_cast<off_t>(offset));
            if (put < 0 && errno == EINTR) continue;
            if (put <= 0) return false;
            at += put; offset += static_cast<u64>(put); left -= static_cast<u64>(put);
        }
        return true;
    }

    bool flush() override {
#if defined(__APPLE__)
        if (::fcntl(fd, F_FULLFSYNC) == 0) return true;
#endif
        return ::fsync(fd) == 0;
    }

    bool barrier() override {
#if defined(__APPLE__) && defined(F_BARRIERFSYNC)
        if (::fcntl(fd, F_BARRIERFSYNC) == 0) return true;
        return flush();
#else
        return ::fsync(fd) == 0;
#endif
    }

    u64 size() const override {
        struct stat st{};
        return ::fstat(fd, &st) == 0 ? static_cast<u64>(st.st_size) : 0;
    }

    bool set_size(u64 bytes) override { return ::ftruncate(fd, static_cast<off_t>(bytes)) == 0; }
    bool punch_hole(u64 offset, u64 bytes) override {
#if defined(__APPLE__)
        // APFS frees whole blocks only.
        struct statfs fs{};
        const u64 block = ::fstatfs(fd, &fs) == 0 && fs.f_bsize ? static_cast<u64>(fs.f_bsize) : 4096;
        const u64 start = (offset + block - 1) / block * block, end = (offset + bytes) / block * block;
        if (end > start) {
            fpunchhole_t hole{};
            hole.fp_offset = static_cast<off_t>(start);
            hole.fp_length = static_cast<off_t>(end - start);
            ::fcntl(fd, F_PUNCHHOLE, &hole);
        }
#elif defined(__linux__) && defined(FALLOC_FL_PUNCH_HOLE)
        ::fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(offset),
                    static_cast<off_t>(bytes));
#endif
        return true;
    }
};

// QEMU's image locks (file-posix, locking=auto: on wherever open file description locks work): a
// shared lock on byte 100 + p for each permission p its opener holds, and on byte 200 + p for each it
// shares with no one; an opener whose permission another has unshared, or who unshares one another
// holds, is refused. Permissions: 0 consistent read, 1 write, 2 write unchanged, 3 resize. A qcow2
// image's opener holds read (and write and resize when writing) and never shares write or resize.
constexpr off_t lock_held_base = 100;
constexpr off_t lock_unshared_base = 200;
constexpr u32 perm_read = 1;
constexpr u32 perm_write = 2;
constexpr u32 perm_resize = 8;
constexpr u32 perm_count = 4;

bool lock_byte(i32 fd, i32 command, off_t at, i16 type, struct flock &found) {
    found = {};
    found.l_whence = SEEK_SET;
    found.l_start = at;
    found.l_len = 1;
    found.l_type = type;
    while (::fcntl(fd, command, &found) == -1) {
        if (errno != EINTR) return false;
    }
    return true;
}

// POSIX record locks, which a process loses when it closes any descriptor of the file.
bool lock_image(i32 fd, bool writable, std::string &error, bool &in_use) {
#if defined(F_OFD_SETLK)
    i32 set = F_OFD_SETLK;
    i32 get = F_OFD_GETLK;
    struct flock probe{};
    if (!lock_byte(fd, F_OFD_GETLK, lock_held_base, F_RDLCK, probe)) {
        set = F_SETLK;
        get = F_GETLK;
    }
#else
    const i32 set = F_SETLK;
    const i32 get = F_GETLK;
#endif
    const u32 held = perm_read | (writable ? perm_write | perm_resize : 0);
    const u32 unshared = perm_write | perm_resize;
    struct flock found{};
    for (u32 p = 0; p < perm_count; ++p) {
        if (((held >> p) & 1) && !lock_byte(fd, set, lock_held_base + p, F_RDLCK, found)) {
            error = std::string("cannot lock the image: ") + std::strerror(errno);
            return false;
        }
        if (((unshared >> p) & 1) && !lock_byte(fd, set, lock_unshared_base + p, F_RDLCK, found)) {
            error = std::string("cannot lock the image: ") + std::strerror(errno);
            return false;
        }
    }
    for (u32 p = 0; p < perm_count; ++p) {
        const bool clash_held = ((held >> p) & 1) && lock_byte(fd, get, lock_unshared_base + p, F_WRLCK, found) &&
                                found.l_type != F_UNLCK;
        const bool clash_unshared = ((unshared >> p) & 1) && lock_byte(fd, get, lock_held_base + p, F_WRLCK, found) &&
                                    found.l_type != F_UNLCK;
        if (clash_held || clash_unshared) {
            error = "the image is in use by another program (xemu or QEMU) or elsewhere in this one";
            in_use = true;
            return false;
        }
    }
    return true;
}

std::unique_ptr<qcow2::file_io> open_host(const std::string &path, bool writable, bool force_share,
                                          std::string &error, bool &in_use) {
    const i32 fd = ::open(path.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0) {
        error = std::strerror(errno);
        return nullptr;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        error = "not a regular file";
        ::close(fd);
        return nullptr;
    }
    if (!(force_share && !writable) && !lock_image(fd, writable, error, in_use)) {
        ::close(fd);
        return nullptr;
    }
    auto file = std::make_unique<host_file>();
    file->fd = fd;
    return file;
}

std::unique_ptr<qcow2::file_io> create_host(const std::string &path, std::string &error) {
    const i32 fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) {
        error = std::strerror(errno);
        return nullptr;
    }
    auto file = std::make_unique<host_file>();
    file->fd = fd;
    return file;
}

// The folder synced so the rename is on the disk.
bool rename_new(const std::string &from, const std::string &to, std::string &error) {
    bool renamed = false;
#if defined(__APPLE__) && defined(RENAME_EXCL)
    renamed = ::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0;
    if (!renamed && errno != ENOTSUP) {
        error = std::strerror(errno);
        return false;
    }
#elif defined(__linux__) && defined(RENAME_NOREPLACE)
    renamed = ::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0;
    if (!renamed && errno != EINVAL && errno != ENOSYS) {
        error = std::strerror(errno);
        return false;
    }
#endif
    if (!renamed) {
        struct stat st{};
        if (::stat(to.c_str(), &st) == 0) {
            error = std::strerror(EEXIST);
            return false;
        }
        if (::rename(from.c_str(), to.c_str()) != 0) {
            error = std::strerror(errno);
            return false;
        }
    }
    const std::string folder = utf8_path(native_path(to).parent_path());
    const i32 dir = ::open(folder.empty() ? "." : folder.c_str(), O_RDONLY | O_CLOEXEC);
    if (dir >= 0) {
        ::fsync(dir);
        ::close(dir);
    }
    return true;
}

bool write_new(const std::string &path, std::span<const u8> bytes, std::string &error) {
    host_file file;
    file.fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (file.fd < 0 || !file.write_at(0, bytes) || !file.flush()) {
        error = std::strerror(errno);
        return false;
    }
    return true;
}

bool map_existing(const std::string &path, u64 bytes, mapped_nvram &out, std::string &error) {
    const i32 fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        error = std::strerror(errno);
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || static_cast<u64>(st.st_size) != bytes) {
        error = "it is " + std::to_string(st.st_size) + " bytes, not " + std::to_string(bytes);
        ::close(fd);
        return false;
    }
    void *view = ::mmap(nullptr, static_cast<size_t>(bytes), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) {
        error = std::strerror(errno);
        ::close(fd);
        return false;
    }
    out.fd = fd;
    out.bytes = static_cast<u8 *>(view);
    return true;
}
#endif

// A name an image stores: an absolute one as it is, a relative one against the naming image's
// directory.
std::unique_ptr<qcow2::file_io> open_named(const qcow2::file_request &request, std::string &opened_path,
                                           std::string &error) {
    const std::string stored(request.stored_name);
    std::filesystem::path name = native_path(stored);
    if (!name.is_absolute() && !name.has_root_directory())
        name = native_path(std::string(request.image_path)).parent_path() / name;
    opened_path = utf8_path(name);
    return open_file(opened_path, request.writable, error);
}

} // namespace

std::unique_ptr<qcow2::file_io> open_file(const std::string &path, bool writable, std::string &error,
                                          bool force_share, bool *in_use) {
    bool refused = false;
    std::unique_ptr<qcow2::file_io> file = open_host(path, writable, force_share, error, refused);
    if (in_use) *in_use = refused;
    return file;
}

bool inflate(std::span<const u8> in, std::span<u8> out) {
    tinfl_decompressor decompressor;
    tinfl_init(&decompressor);
    size_t in_bytes = in.size();
    size_t out_bytes = out.size();
    const tinfl_status status = tinfl_decompress(&decompressor, in.data(), &in_bytes, out.data(), out.data(),
                                                 &out_bytes, TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    // A full out is the whole cluster, whatever data follows it.
    return (status == TINFL_STATUS_DONE || status == TINFL_STATUS_HAS_MORE_OUTPUT) && out_bytes == out.size();
}

qcow2::open_options options() {
    qcow2::open_options result;
    result.open_file = &open_named;
    result.inflate = &inflate;
    return result;
}

bool is_raw_xbox_disk(const std::string &path, u64 *bytes) {
    // Partition C, the system partition, begins at 8CA80000h on every retail disk and xemu's.
    constexpr u64 partition_c = 0x8ca80000;
    std::error_code fs_error;
    const std::filesystem::path native = native_path(path);
    const u64 size = std::filesystem::file_size(native, fs_error);
    if (fs_error || size % 512 || size < partition_c + 4096) return false;
    std::string why;
    const std::unique_ptr<qcow2::file_io> file = open_file(path, false, why, true);
    u8 magic[4]{};
    if (!file || !file->read_at(partition_c, magic) || std::memcmp(magic, "FATX", 4) != 0) return false;
    if (bytes) *bytes = size;
    return true;
}

bool is_xbox_hard_disk(const std::string &path) {
    std::string why;
    const std::unique_ptr<qcow2::file_io> file = open_file(path, false, why, true);
    u8 magic[4]{};
    if (file && file->read_at(0, magic) && magic[0] == 'Q' && magic[1] == 'F' && magic[2] == 'I' && magic[3] == 0xfb)
        return true;
    return is_raw_xbox_disk(path);
}

std::unique_ptr<qcow2::image> open_disk(const std::string &path, bool writable, std::string &note,
                                        std::string &error, bool &in_use) {
    note.clear();
    error.clear();
    in_use = false;
    const std::string name = utf8_path(native_path(path).filename());
    const std::string busy = name + " is open in another program (xemu or QEMU) or elsewhere in Emusyne";
    // A raw disk is the data file of an image whose tables are made here, in memory, every cluster at its own
    // offset in it: what the machine writes goes to the raw file as it is.
    u64 raw_bytes = 0;
    const bool raw = is_raw_xbox_disk(path, &raw_bytes);
    const auto open_image = [&](std::unique_ptr<qcow2::file_io> file, bool open_writable,
                                std::string &why) -> std::unique_ptr<qcow2::image> {
        auto image = std::make_unique<qcow2::image>();
        qcow2::open_options opened = options();
        opened.writable = open_writable;
        if (!raw) return image->open(std::move(file), path, opened, why) ? std::move(image) : nullptr;
        auto tables = std::make_unique<qcow2::memory_file>();
        if (!qcow2::create_raw_view(*tables, raw_bytes, name, why)) return nullptr;
        auto data = std::make_shared<std::unique_ptr<qcow2::file_io>>(std::move(file));
        opened.open_file = [data, path](const qcow2::file_request &request, std::string &opened_path,
                                        std::string &failure) -> std::unique_ptr<qcow2::file_io> {
            if (request.role != qcow2::FR_data || !*data) {
                failure = "a raw disk has no other files";
                return nullptr;
            }
            opened_path = path;
            return std::move(*data);
        };
        return image->open(std::move(tables), path, opened, why) ? std::move(image) : nullptr;
    };
    std::string why;
    if (writable) {
        // A process without open file description locks loses every lock on a file when it closes
        // any descriptor of it.
        std::unique_ptr<qcow2::file_io> file = open_file(path, true, why, false, &in_use);
        if (in_use) {
            error = busy;
            return nullptr;
        }
        if (!file) note = "its file cannot be written (" + why + ")";
        else if (auto image = open_image(std::move(file), true, why)) return image;
        else note = why;
    }
    std::unique_ptr<qcow2::file_io> file = open_file(path, false, why, false, &in_use);
    if (!file) {
        error = in_use ? busy : why;
        return nullptr;
    }
    auto image = open_image(std::move(file), false, why);
    if (!image) {
        error = why;
        note.clear();
        return nullptr;
    }
    return image;
}

bool create_disk(const std::string &path, u64 size, std::span<const disk_piece> pieces, std::string &error) {
    error.clear();
    const std::filesystem::path final_path = native_path(path);
    const std::string name = utf8_path(final_path.filename());
    std::error_code fs_error;
    if (std::filesystem::exists(final_path, fs_error)) {
        error = "there is already a file called " + name;
        return false;
    }
    for (const disk_piece &piece : pieces) {
        if (piece.offset > size || piece.bytes.size() > size - piece.offset) {
            error = "the new disk's contents do not fit it";
            return false;
        }
    }
    if (final_path.has_parent_path()) std::filesystem::create_directories(final_path.parent_path(), fs_error);
    const std::string temporary = path + ".part";
    std::filesystem::remove(native_path(temporary), fs_error);
    std::string why;
    std::unique_ptr<qcow2::file_io> file = create_host(temporary, why);
    if (!file) {
        error = name + " cannot be made in its folder (" + why + ")";
        return false;
    }
    bool made = qcow2::create(*file, size, why);
    if (made) {
        qcow2::image image;
        qcow2::open_options opened = options();
        opened.writable = true;
        made = image.open(std::move(file), temporary, opened, why);
        for (size_t n = 0; made && n < pieces.size(); ++n) made = image.write(pieces[n].offset, pieces[n].bytes);
        if (made) made = image.close();
        if (!made && why.empty()) why = image.error();
    }
    file.reset();
    if (made) made = rename_new(temporary, path, why);
    if (made) return true;
    std::filesystem::remove(native_path(temporary), fs_error);
    error = name + " could not be made (" + why + ")";
    return false;
}

bool save_file(const std::string &path, std::span<const u8> bytes, std::string &error) {
    error.clear();
    const std::filesystem::path final_path = native_path(path);
    std::error_code fs_error;
    if (std::filesystem::exists(final_path, fs_error)) {
        error = "there is already a file called " + utf8_path(final_path.filename());
        return false;
    }
    if (final_path.has_parent_path()) std::filesystem::create_directories(final_path.parent_path(), fs_error);
    const std::string temporary = path + ".part";
    std::filesystem::remove(native_path(temporary), fs_error);
    if (write_new(temporary, bytes, error) && rename_new(temporary, path, error)) return true;
    std::filesystem::remove(native_path(temporary), fs_error);
    return false;
}

mapped_nvram::~mapped_nvram() {
#if defined(_WIN32)
    if (bytes) {
        FlushViewOfFile(bytes, 0);
        FlushFileBuffers(static_cast<HANDLE>(file));
        UnmapViewOfFile(bytes);
    }
    if (mapping) CloseHandle(static_cast<HANDLE>(mapping));
    if (file) CloseHandle(static_cast<HANDLE>(file));
#else
    if (bytes) {
        ::msync(bytes, machine_nvram::file_bytes, MS_SYNC);
        ::munmap(bytes, machine_nvram::file_bytes);
    }
    if (fd >= 0) ::close(fd);
#endif
}

std::unique_ptr<mapped_nvram> map_nvram(const std::string &disk_path, bool &created, std::string &error) {
    created = false;
    error.clear();
    const std::string path = disk_path + ".nvram";
    std::error_code fs_error;
    if (!std::filesystem::exists(native_path(path), fs_error)) {
        const std::string temporary = path + ".part";
        std::filesystem::remove(native_path(temporary), fs_error);
        const std::vector<u8> empty(machine_nvram::file_bytes);
        if (!write_new(temporary, empty, error) || !rename_new(temporary, path, error)) {
            std::filesystem::remove(native_path(temporary), fs_error);
            return nullptr;
        }
        created = true;
    }
    auto mapped = std::make_unique<mapped_nvram>();
    if (!map_existing(path, machine_nvram::file_bytes, *mapped, error)) return nullptr;
    return mapped;
}

}
