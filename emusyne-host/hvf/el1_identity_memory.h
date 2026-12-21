#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace el1::identity_memory {
struct span { uint64_t address; size_t bytes; };
bool capture_startup();
bool capture_allocator(bool (*owns)(const void *));
bool capture_images_and_files();
bool capture_thread();
bool capture_environment();
bool add(void *address, size_t bytes);
// A file mapped after the inventory, adopted at a guest's first touch: a regular file's mapping, the
// whole region, as at startup (its vnode's, so a temporary file unlinked at once counts). Every way a
// file mapping leaves the process is seen (forget): the process's own through simplebuf8, the
// guest's as its system calls. The system allocator's memory is not adopted: libmalloc can give a
// region back where no one sees it, and the VM would keep the old pages.
bool adopt(uint64_t address);
// The range left the process (unmapped, or mapped over): it is no longer the VM's. True when any of
// it was.
bool forget(uint64_t address, size_t bytes);
void *reserve(size_t bytes, uint64_t preferred);
std::vector<span> intersections(uint64_t address, size_t bytes);
bool contains(uint64_t address, size_t bytes);
// To stderr: the VM's span holding `address`, and each registration that added it (with the code that did).
void describe(uint64_t address);
// To stderr: each range the VM counts as its own whose host region (its tag, its file, mapped at all) has changed since
// it was added, once each. The count of those newly found.
size_t audit(const char *when);
// In macOS's shared libraries (dyld's shared cache).
bool in_shared_cache(uint64_t address, size_t bytes);
std::vector<span> snapshot();
void restore(std::vector<span> inventory);
}
