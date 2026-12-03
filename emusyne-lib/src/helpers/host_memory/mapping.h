#pragma once
// A guest unit's map, protect and unmap: the host's mapping service. A resident host (EL1, WHP, KVM)
// installs its mapping_backend (services.h) once the guest's memory exists, registering the
// backings and windows it was given; until then, and on the process host, the calls are the
// operating system's own. Each guest unit holds one, as it holds its own statics.
#include "services.h"
#include <cerrno>
#include <cstdio>
#if defined(_WIN32)
#include "win32.h"
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace host_memory {
// A file of bytes that views and windows map (POSIX: shared memory, unlinked; Windows: a committed
// section). -1 when it cannot be made.
inline int create_backing(size_t bytes, const char *name = "emusyne-backing") {
#if defined(_WIN32)
    (void)name;
    return win32::create_committed_backing(bytes);
#else
#if defined(__APPLE__)
    char path[64];
    static int serial;
    std::snprintf(path, sizeof path, "/%s.%d.%d", name, static_cast<int>(getpid()), serial++);
    const int fd = shm_open(path, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd >= 0) shm_unlink(path);
#else
    const int fd = static_cast<int>(syscall(SYS_memfd_create, name, 0u));
#endif
    if (fd >= 0 && ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
#endif
}

inline void close_backing(int fd) {
#if defined(_WIN32)
    win32::close_backing(fd);
#else
    ::close(fd);
#endif
}

struct mapping_service {
    mapping_backend backend{};

    void *map(void *address, size_t bytes, int prot, int flags, int fd, uint64_t offset) const {
        if (backend.map) return backend.map(backend.opaque, address, bytes, prot, flags, fd, offset);
#if defined(_WIN32)
        return win32::map(address, bytes, prot, flags, fd, offset);
#else
        return ::mmap(address, bytes, prot, flags, fd, static_cast<off_t>(offset));
#endif
    }

    int protect(void *address, size_t bytes, int prot) const {
        if (backend.protect) return backend.protect(backend.opaque, address, bytes, prot);
#if defined(_WIN32)
        return win32::protect(address, bytes, prot);
#else
        return ::mprotect(address, bytes, prot);
#endif
    }

    // The host's own unmap: the mapping and its address space go back to the operating system.
    static int unmap_host(void *address, size_t bytes) {
#if defined(_WIN32)
        return win32::unmap(address, bytes);
#else
        return ::munmap(address, bytes);
#endif
    }

    // A resident backend's unmap takes the pages out of the VM; the process keeps its reservation.
    int unmap(void *address, size_t bytes) const {
        if (backend.unmap) return backend.unmap(backend.opaque, address, bytes);
        return unmap_host(address, bytes);
    }

    // Given back for good: out of the VM if a backend is installed, then to the operating system.
    int release(void *address, size_t bytes) const {
        if (!backend.unmap) return unmap_host(address, bytes);
        const int vm = backend.unmap(backend.opaque, address, bytes);
        return unmap_host(address, bytes) | vm;
    }

    // Installs a resident host's backend over memory the process made: each backing (a file's
    // range and its host view) and window registered with it first. False leaves none installed.
    struct backing_range { int fd; uint64_t offset; void *host; size_t bytes; };
    struct window_range { void *address; size_t bytes; };
    bool install(const mapping_backend &resident, const backing_range *backings, size_t backing_count,
                 const window_range *windows, size_t window_count) {
        if (backend.map || !resident.backing || !resident.window || !resident.map || !resident.protect ||
            !resident.unmap)
            return false;
        for (size_t n = 0; n < backing_count; n++)
            if (!resident.backing(resident.opaque, backings[n].fd, backings[n].offset, backings[n].host,
                                  backings[n].bytes))
                return false;
        for (size_t n = 0; n < window_count; n++)
            if (!resident.window(resident.opaque, windows[n].address, windows[n].bytes)) return false;
        backend = resident;
        return true;
    }

    void remove() { backend = {}; }
};
} // namespace host_memory
