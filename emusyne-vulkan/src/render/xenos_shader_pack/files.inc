std::string cache_folder() {
    std::string base;
#if defined(_WIN32)
    if (const char *local = std::getenv("LOCALAPPDATA")) base = std::string(local) + "\\emusyne\\cache";
#elif defined(__APPLE__)
    if (const char *home = std::getenv("HOME")) base = std::string(home) + "/Library/Caches/emusyne";
#else
    if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) base = std::string(xdg) + "/emusyne";
    else if (const char *home = std::getenv("HOME")) base = std::string(home) + "/.cache/emusyne";
#endif
    return base;
}

bool read_file(const std::string &path, std::vector<u8> &out) {
    out.clear();
    FILE *file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    if (size > 0) {
        out.resize(static_cast<size_t>(size));
        if (std::fread(out.data(), 1, out.size(), file) != out.size()) out.clear();
    }
    std::fclose(file);
    return !out.empty();
}

// Whole, or not at all: written beside, then renamed over it.
void write_file(const std::string &path, const std::vector<u8> &data) {
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ignored);
    const std::string partial = path + ".part";
    FILE *file = std::fopen(partial.c_str(), "wb");
    if (!file) return;
    const bool written = std::fwrite(data.data(), 1, data.size(), file) == data.size();
    if (std::fclose(file) == 0 && written) std::filesystem::rename(partial, path, ignored);
    else ignored = std::make_error_code(std::errc::io_error);
    if (ignored) std::remove(partial.c_str());
}

// A cache's bytes behind what `data` holds. Not where there is no memory for them (asked for first in a way that can say no:
// the cache of the 43,641 pipelines compiled from Mirror's Edge's disc was 1.06 GB, and the program ended at this point).
bool cache_append(VkDevice device, VkPipelineCache cache, std::vector<u8> &data) {
    if (!cache) return true;
    const size_t before = data.size();
    VkResult result = VK_INCOMPLETE;
    for (int tries = 0; tries < 3 && result == VK_INCOMPLETE; ++tries) {
        size_t size = 0;
        if (vkGetPipelineCacheData(device, cache, &size, nullptr) != VK_SUCCESS) return false;
        const size_t room = before + size + size / 8;
        if (room > data.capacity()) {
            if (const std::unique_ptr<u8[]> probe(new (std::nothrow) u8[room]); !probe) {
                std::fprintf(stderr, "[xenos] no memory for the driver's caches (%.0f MB): not written\n", static_cast<double>(room) / 1e6);
                return false;
            }
            data.reserve(room);
        }
        data.resize(room);
        size = room - before;
        result = vkGetPipelineCacheData(device, cache, &size, data.data() + before);
        data.resize(before + size);
    }
    return result == VK_SUCCESS;
}
bool cache_data(VkDevice device, VkPipelineCache cache, std::vector<u8> &data) {
    data.clear();
    return cache_append(device, cache, data);
}
