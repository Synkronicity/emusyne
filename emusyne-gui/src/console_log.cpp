#include "console_log.h"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <thread>
#include "helpers/int.h"

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {
// The most the log holds: past it the log keeps its first megabyte and goes on after that, so a long session
// keeps how it began and its newest output.
constexpr u64 log_limit = 32ull << 20;
constexpr u64 log_head = 1ull << 20;
// What is kept of the output written before open() names the folder.
constexpr size_t early_limit = 4u << 20;
constexpr size_t chunk_bytes = 64u << 10;

struct stream_pipe {
    int console{-1};            // what the copier writes to: the stream's file before start()
    int read_end{-1}, write_end{-1};
    std::atomic<bool> busy{};   // a chunk taken from the pipe is being written out
    std::atomic<bool> ended{};  // every writing end closed and the pipe read out
    std::thread copier;
    char chunk[chunk_bytes]{};
};

struct log_state {
    bool started{};
    std::atomic<bool> stopped{};
    int consoles[2]{-1, -1};    // stdout's and stderr's files before start()
    stream_pipe pipes[2];
    i32 pipe_count{};
    std::mutex lock;            // the file and the early output, shared by the copiers, open() and contents()
    std::FILE *file{};
    bool full{};                // the file could not be cut back: it takes no more
    std::string file_path, old_file_path;
    u64 file_bytes{}, dropped{};
    std::string early;
    u64 early_dropped{};
#if defined(_WIN32)
    std::thread flusher;
#endif
};

// Never destroyed: a copier can still run while exit destroys statics.
log_state &state() {
    static log_state *const s = new log_state;
    return *s;
}

#if defined(_WIN32)
int stream_console(int fd) {
    const intptr_t handle = _get_osfhandle(fd);
    if (handle == -1 || handle == -2) return -1;  // started without a console
    const int copy = _dup(fd);
    // The stream's own text mode turns its "\n" into "\r\n" before the pipe: the copy passes bytes as they are.
    if (copy >= 0) _setmode(copy, _O_BINARY);
    return copy;
}
bool same_file(int a, int b) {
    if (a < 0 || b < 0) return a < 0 && b < 0;
    const HANDLE handle_a = reinterpret_cast<HANDLE>(_get_osfhandle(a));
    const HANDLE handle_b = reinterpret_cast<HANDLE>(_get_osfhandle(b));
    DWORD mode = 0;
    if (GetConsoleMode(handle_a, &mode) && GetConsoleMode(handle_b, &mode)) return true;
    BY_HANDLE_FILE_INFORMATION info_a{}, info_b{};
    if (!GetFileInformationByHandle(handle_a, &info_a) || !GetFileInformationByHandle(handle_b, &info_b)) return false;
    return info_a.dwVolumeSerialNumber == info_b.dwVolumeSerialNumber && info_a.nFileIndexHigh == info_b.nFileIndexHigh &&
           info_a.nFileIndexLow == info_b.nFileIndexLow;
}
bool make_pipe(int (&ends)[2]) { return _pipe(ends, static_cast<unsigned>(chunk_bytes), _O_BINARY | _O_NOINHERIT) == 0; }
i64 read_some(int fd, char *to, size_t size) { return _read(fd, to, static_cast<unsigned>(size)); }
bool write_all(int fd, const char *from, size_t size) {
    while (size) {
        const int wrote = _write(fd, from, static_cast<unsigned>(size));
        if (wrote <= 0) return false;
        from += wrote;
        size -= static_cast<size_t>(wrote);
    }
    return true;
}
void put_stream(int from, int stream) { _dup2(from, stream); }
void close_fd(int fd) { _close(fd); }
void nap_ms(u32 ms) { Sleep(ms); }
// Another run's log open for writing refuses this one's.
std::FILE *open_log_file(const fs::path &path) { return _wfsopen(path.c_str(), L"w+b", _SH_DENYWR); }
bool cut_file(std::FILE *file, u64 size) { return _chsize(_fileno(file), static_cast<long>(size)) == 0; }
#else
int stream_console(int fd) { return fcntl(fd, F_DUPFD_CLOEXEC, 3); }
bool same_file(int a, int b) {
    struct stat info_a{}, info_b{};
    const bool has_a = a >= 0 && fstat(a, &info_a) == 0, has_b = b >= 0 && fstat(b, &info_b) == 0;
    if (!has_a || !has_b) return !has_a && !has_b;
    return info_a.st_dev == info_b.st_dev && info_a.st_ino == info_b.st_ino;
}
bool make_pipe(int (&ends)[2]) {
    if (pipe(ends) != 0) return false;
    fcntl(ends[0], F_SETFD, FD_CLOEXEC);
    fcntl(ends[1], F_SETFD, FD_CLOEXEC);
    return true;
}
i64 read_some(int fd, char *to, size_t size) {
    for (;;) {
        const ssize_t got = read(fd, to, size);
        if (got >= 0 || errno != EINTR) return got;
    }
}
bool write_all(int fd, const char *from, size_t size) {
    while (size) {
        const ssize_t wrote = write(fd, from, size);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) return false;
        from += wrote;
        size -= static_cast<size_t>(wrote);
    }
    return true;
}
u64 pending(int fd) {
    int available = 0;
    if (ioctl(fd, FIONREAD, &available) != 0 || available < 0) return 0;
    return static_cast<u64>(available);
}
void put_stream(int from, int stream) {
    while (dup2(from, stream) < 0 && errno == EINTR) {}
}
void close_fd(int fd) { close(fd); }
void nap_ms(u32 ms) {
    const timespec span{0, static_cast<long>(ms) * 1000000L};
    nanosleep(&span, nullptr);
}
std::FILE *open_log_file(const fs::path &path) {
    std::FILE *file = std::fopen(path.c_str(), "w+b");
    if (file) fcntl(fileno(file), F_SETFD, FD_CLOEXEC);
    return file;
}
bool cut_file(std::FILE *file, u64 size) { return ftruncate(fileno(file), static_cast<off_t>(size)) == 0; }
#endif

// Under s.lock.
void write_file(log_state &s, const char *data, size_t size) {
    if (!s.file || s.full || !size) return;
    if (s.file_bytes + size > log_limit) {
        std::fflush(s.file);
        if (!cut_file(s.file, log_head) || std::fseek(s.file, static_cast<long>(log_head), SEEK_SET) != 0) {
            s.full = true;
            return;
        }
        s.dropped += s.file_bytes - log_head;
        char note[160];
        const i32 length = std::snprintf(note, sizeof note,
                                         "\n[log] %.1f MB of this run's output left out here: the log keeps its "
                                         "first MB and its newest\n",
                                         static_cast<f64>(s.dropped) / 1048576.0);
        std::fwrite(note, 1, static_cast<size_t>(length), s.file);
        s.file_bytes = log_head + static_cast<u64>(length);
    }
    std::fwrite(data, 1, size, s.file);
    std::fflush(s.file);
    s.file_bytes += size;
}

void keep(log_state &s, const char *data, size_t size) {
    std::lock_guard guard(s.lock);
    if (s.file) {
        write_file(s, data, size);
        return;
    }
    const size_t taken = std::min(size, early_limit - std::min(early_limit, s.early.size()));
    s.early.append(data, taken);
    s.early_dropped += size - taken;
}

// The copiers allocate nothing: a thread that allocates before the WHP heap is registered unsettles its spans.
void copy_pipe(log_state &s, stream_pipe &p) {
    char *const chunk = p.chunk;
    int console = p.console;
    for (;;) {
        const i64 got = read_some(p.read_end, chunk, chunk_bytes);
        if (got <= 0) break;
        p.busy.store(true);
        const size_t size = static_cast<size_t>(got);
        // A console that takes no more (its terminal closed) is left; the log goes on.
        if (console >= 0 && !write_all(console, chunk, size)) console = -1;
        keep(s, chunk, size);
        p.busy.store(false);
    }
    p.ended.store(true);
}

void start_copiers(log_state &s) {
#if !defined(_WIN32)
    // The copiers take no signals: one sent to the process goes to a thread that handles it.
    sigset_t all, before;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
#endif
    for (i32 i = 0; i < s.pipe_count; ++i) s.pipes[i].copier = std::thread(copy_pipe, std::ref(s), std::ref(s.pipes[i]));
#if !defined(_WIN32)
    pthread_sigmask(SIG_SETMASK, &before, nullptr);
#endif
}

// Async-signal-safe (on_abort).
void restore_streams(log_state &s) {
    for (i32 stream = 0; stream < 2; ++stream) {
        if (s.consoles[stream] >= 0) put_stream(s.consoles[stream], stream + 1);
        else close_fd(stream + 1);
    }
    for (i32 i = 0; i < s.pipe_count; ++i) close_fd(s.pipes[i].write_end);
}

bool copied_out(const log_state &s) {
    for (i32 i = 0; i < s.pipe_count; ++i)
        if (!s.pipes[i].ended.load()) return false;
    return true;
}

// A program this one started can hold a pipe open past this one's end: at most a second.
void wait_copied(const log_state &s) {
    for (i32 waited = 0; waited < 200 && !copied_out(s); ++waited) nap_ms(5);
}

// At exit: the streams back on their consoles, with what the pipes still held.
void stop() {
    log_state &s = state();
    std::fflush(stdout);
    std::fflush(stderr);
    if (s.stopped.exchange(true)) return;
#if defined(_WIN32)
    if (s.flusher.joinable()) s.flusher.join();
    std::fflush(stdout);
    std::fflush(stderr);
#endif
    restore_streams(s);
    wait_copied(s);
    const bool all_out = copied_out(s);
    for (i32 i = 0; i < s.pipe_count; ++i) {
        if (s.pipes[i].ended.load()) s.pipes[i].copier.join();
        else s.pipes[i].copier.detach();
    }
    if (!all_out) return;
    std::lock_guard guard(s.lock);
    if (s.file) std::fclose(s.file);
    s.file = nullptr;
}

// abort() (an assert, std::terminate) ends the process before the copiers wrote out what it said last.
void on_abort(int) {
    log_state &s = state();
    if (s.stopped.exchange(true)) return;
    restore_streams(s);
    wait_copied(s);
}

#if !defined(_WIN32)
// A program this one starts writes to the console: a pipe it kept would go unread once this one ends.
void in_child() {
    log_state &s = state();
    if (s.stopped.load()) return;
    for (i32 stream = 0; stream < 2; ++stream)
        if (s.consoles[stream] >= 0) put_stream(s.consoles[stream], stream + 1);
}
#endif

// What the streams wrote until now, out of the pipes: both empty and idle twice, a moment apart (a copier
// between taking a chunk and marking itself busy is that moment). Output that never stops leaves them empty
// at no time: at most about a fifth of a second.
void settle(const log_state &s) {
    std::fflush(stdout);
    std::fflush(stderr);
    const auto idle = [&s] {
        for (i32 i = 0; i < s.pipe_count; ++i) {
            const stream_pipe &p = s.pipes[i];
#if defined(_WIN32)
            // A peek at the pipe waits behind the copier's read of it: Windows serializes a handle's I/O.
            if (!p.ended.load() && p.busy.load()) return false;
#else
            if (!p.ended.load() && (p.busy.load() || pending(p.read_end))) return false;
#endif
        }
        return true;
    };
    for (i32 tries = 0; tries < 50; ++tries) {
        if (idle()) {
            nap_ms(2);
            if (idle()) return;
        }
        nap_ms(2);
    }
}
}

bool console_log::start() {
    log_state &s = state();
    if (s.started) return true;
    std::fflush(stdout);
    std::fflush(stderr);
    s.consoles[0] = stream_console(1);
    s.consoles[1] = stream_console(2);
    s.pipe_count = same_file(s.consoles[0], s.consoles[1]) ? 1 : 2;
    for (i32 i = 0; i < s.pipe_count; ++i) {
        int ends[2];
        if (!make_pipe(ends)) {
            for (i32 made = 0; made < i; ++made) {
                close_fd(s.pipes[made].read_end);
                close_fd(s.pipes[made].write_end);
            }
            for (int &console : s.consoles) {
                if (console >= 0) close_fd(console);
                console = -1;
            }
            s.pipe_count = 0;
            return false;
        }
        s.pipes[i].read_end = ends[0];
        s.pipes[i].write_end = ends[1];
        s.pipes[i].console = s.consoles[s.pipe_count == 1 ? 1 : i];
    }
    for (i32 stream = 0; stream < 2; ++stream) {
        const int write_end = s.pipes[s.pipe_count == 1 ? 0 : stream].write_end;
#if defined(_WIN32)
        // The stream keeps its mode (text: "\n" written as "\r\n"); the pipe's end it writes to now is binary.
        const int mode = _setmode(stream + 1, _O_BINARY);
        put_stream(write_end, stream + 1);
        if (mode != -1) _setmode(stream + 1, mode);
#else
        put_stream(write_end, stream + 1);
#endif
    }
    s.early.reserve(early_limit);
    start_copiers(s);
#if defined(_WIN32)
    // Windows has no line buffering, and an unbuffered stream writes a pipe one character at a time: each
    // stream is buffered whole and written out every few milliseconds, so a line is never split.
    static char stdout_buffer[16384], stderr_buffer[16384];
    std::setvbuf(stdout, stdout_buffer, _IOFBF, sizeof stdout_buffer);
    std::setvbuf(stderr, stderr_buffer, _IOFBF, sizeof stderr_buffer);
    s.flusher = std::thread([&s] {
        while (!s.stopped.load()) {
            nap_ms(5);
            std::fflush(stdout);
            std::fflush(stderr);
        }
    });
#else
    // Each line out as it ends, as a console's stdout is.
    std::setvbuf(stdout, nullptr, _IOLBF, BUFSIZ);
#endif
    s.started = true;
    std::atexit(stop);
    std::signal(SIGABRT, on_abort);
#if !defined(_WIN32)
    pthread_atfork(nullptr, nullptr, in_child);
#endif
    return true;
}

void console_log::open(const std::string &folder) {
    log_state &s = state();
    std::string message;
    {
        // Nothing written to the streams under the lock: a full pipe waits for a copier, which waits for it.
        std::lock_guard guard(s.lock);
        if (!s.started || s.file || folder.empty()) return;
        std::error_code error;
        const fs::path dir(folder), now = dir / "emusyne-log.txt", old = dir / "emusyne-log.old.txt";
        fs::create_directories(dir, error);
        if (fs::exists(now, error)) {
            fs::remove(old, error);
            fs::rename(now, old, error);
        }
        s.file = open_log_file(now);
        if (s.file) std::setvbuf(s.file, nullptr, _IONBF, 0);
        if (!s.file) {
            message = "[log] cannot write " + now.string();
        } else {
            s.file_path = now.string();
            if (fs::exists(old, error)) s.old_file_path = old.string();
            write_file(s, s.early.data(), s.early.size());
            if (s.early_dropped) {
                const std::string note = "[log] " + std::to_string(s.early_dropped) +
                                         " bytes written before the settings folder was known were left out\n";
                write_file(s, note.data(), note.size());
            }
            s.early.clear();
            s.early.shrink_to_fit();
            message = "[log] " + s.file_path;
        }
    }
    std::fprintf(stderr, "%s\n", message.c_str());
}

std::string console_log::path() {
    log_state &s = state();
    std::lock_guard guard(s.lock);
    return s.file_path;
}

std::string console_log::old_path() {
    log_state &s = state();
    std::lock_guard guard(s.lock);
    return s.old_file_path;
}

std::string console_log::contents() {
    log_state &s = state();
    if (s.started && !s.stopped.load()) settle(s);
    std::lock_guard guard(s.lock);
    if (!s.file) return s.early;
    std::string text;
    std::fflush(s.file);
    if (std::fseek(s.file, 0, SEEK_END) != 0) return text;
    const long size = std::ftell(s.file);
    if (size > 0 && std::fseek(s.file, 0, SEEK_SET) == 0) {
        text.resize(static_cast<size_t>(size));
        text.resize(std::fread(text.data(), 1, text.size(), s.file));
    }
    std::fseek(s.file, 0, SEEK_END);
    return text;
}
