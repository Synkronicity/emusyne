#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "helpers/fatx/xbox360_content.h"
#include "xbox360_title_update_files.h"

// Xbox 360 drives and title updates without the GUI (xbox360_title_update_files): the drive's
// volumes, the title updates on it, the host's library of them, and XboxUnity's listing.
namespace {

namespace tu = xbox360_title_update_files;
using xbox360_content::version_text;

std::string hex8(u32 v) {
    char text[16];
    std::snprintf(text, sizeof text, "%08X", v);
    return text;
}

std::string hex_digest(const sha1::digest &d) {
    std::string out;
    char two[3];
    for (const u8 b : d) std::snprintf(two, sizeof two, "%02X", b), out += two;
    return out;
}

fatx::times now_stamps() {
    const std::time_t t = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    const u32 stamp = fatx::encode_time({u32(local.tm_year + 1900), u32(local.tm_mon + 1), u32(local.tm_mday),
                                         u32(local.tm_hour), u32(local.tm_min), u32(local.tm_sec)},
                                        fatx::xbox360_epoch);
    return {stamp, stamp, stamp};
}

void print_update(const xbox360_content::title_update &u, const std::string &where) {
    std::printf("%s  %s -> %s  %10llu bytes  %s  \"%s\"  %s\n", hex8(u.title_id).c_str(), version_text(u.source_version).c_str(),
                version_text(u.target_version).c_str(), static_cast<unsigned long long>(u.size),
                hex_digest(u.content_id).c_str(), u.title_name.empty() ? u.display_name.c_str() : u.title_name.c_str(),
                where.c_str());
}

std::string split_part(const std::string &spec, std::string &path) {
    const size_t colon = spec.find(':');
    if (colon == std::string::npos) {
        path = spec;
        return "data";
    }
    path = spec.substr(colon + 1);
    return spec.substr(0, colon);
}

} // namespace

i32 run_x360_tu_tool(i32 argc, char **argv) {
    if (argc < 3) return -1;
    const std::string tool = argv[1];
    std::string error;
    if (tool == "--x360-fatx-ls" || tool == "--x360-fatx-check") {
        tu::raw_file_io io;
        if (!io.open(argv[2], false, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
            return 1;
        }
        if (tool == "--x360-fatx-check") {
            i32 status = 0;
            for (const fatx::xbox360_partition &p : fatx::xbox360_partitions) {
                if (argc > 3 && !fatx::same_name(p.name, argv[3])) continue;
                fatx::volume v;
                if (!v.open_xbox360_partition(io, p.name)) {
                    std::printf("%s: %s\n", p.name, v.error().c_str());
                    status = 1;
                    continue;
                }
                const fatx::check_report r = v.check();
                std::printf("%s: %s: %llu files, %llu folders, %llu clusters used, %llu free; %llu errors, %llu lost\n", p.name,
                            r.clean() ? "clean" : "PROBLEMS", static_cast<unsigned long long>(r.files),
                            static_cast<unsigned long long>(r.directories), static_cast<unsigned long long>(r.used_clusters),
                            static_cast<unsigned long long>(r.free_clusters), static_cast<unsigned long long>(r.errors),
                            static_cast<unsigned long long>(r.lost_clusters));
                for (const std::string &m : r.messages) std::printf("    %s\n", m.c_str());
                if (!r.clean()) status = 1;
            }
            return status;
        }
        std::string path;
        const std::string part = split_part(argc > 3 ? argv[3] : "data:", path);
        fatx::volume v;
        std::vector<fatx::entry> entries;
        if (!v.open_xbox360_partition(io, part) || !v.list(path, entries)) {
            std::fprintf(stderr, "%s:%s: %s\n", part.c_str(), path.c_str(), v.error().c_str());
            return 1;
        }
        for (const fatx::entry &e : entries)
            std::printf("%s %02x %10u  %s  %s%s\n", e.directory() ? "d" : "-", e.attributes, e.size,
                        fatx::time_text(e.stamps.written, v.epoch()).c_str(), e.name.c_str(), e.directory() ? "/" : "");
        return 0;
    }
    if (tool == "--tu-disc") {
        xbox360_content::execution x;
        if (!tu::disc_title(argv[2], x, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
            return 1;
        }
        std::printf("title %s  media %s  version %s (base %s)  disc %u of %u\n", hex8(x.title_id).c_str(),
                    hex8(x.media_id).c_str(), version_text(x.version).c_str(), version_text(x.base_version).c_str(),
                    x.disc_number, x.disc_count);
        return 0;
    }
    if (tool == "--tu-check") {
        std::vector<u8> bytes;
        xbox360_content::title_update u;
        if (!tu::read_title_update(argv[2], bytes, u, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
            return 1;
        }
        print_update(u, "hashes checked");
        return 0;
    }
    if (tool == "--tu-library") {
        std::vector<tu::library_update> found;
        std::vector<std::string> skipped;
        if (!tu::list_library(argv[2], found, skipped)) return 1;
        for (const tu::library_update &u : found) print_update(u.update, u.path);
        for (const std::string &s : skipped) std::printf("not a title update: %s\n", s.c_str());
        return 0;
    }
    if (tool == "--tu-unity") {
        // A listing saved from XboxUnity (TitleUpdateInfo.php) read as the GUI reads it.
        std::ifstream in(argv[2]);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<tu::xboxunity::offer> offers;
        if (!tu::xboxunity::parse_listing(text, offers, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
            return 1;
        }
        for (const tu::xboxunity::offer &o : offers)
            std::printf("media %s  TU %u  id %s  %llu KiB  base %s  %s  %s  %s\n", hex8(o.media_id).c_str(), o.number,
                        o.id.c_str(), static_cast<unsigned long long>(o.kib), o.base_version.c_str(), o.uploaded.c_str(),
                        o.content_id.c_str(), o.name.c_str());
        return 0;
    }
    const bool writes = tool == "--tu-install" || tool == "--tu-remove";
    if (tool != "--tu-list" && !writes) return -1;
    if (writes && argc < 4) return -1;
    std::unique_ptr<tu::opened_drive> drive = tu::open_drive(argv[2], writes, error);
    if (!drive) {
        std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
        return 1;
    }
    if (tool == "--tu-install") {
        std::vector<u8> bytes;
        xbox360_content::title_update u;
        xbox360_content::installed_update done;
        if (!tu::read_title_update(argv[3], bytes, u, error) ||
            !xbox360_content::install_title_update(drive->data, bytes, std::filesystem::path(argv[3]).filename().string(),
                                                   now_stamps(), done, error) ||
            !tu::close_drive(*drive, error)) {
            std::fprintf(stderr, "install failed: %s\n", error.c_str());
            return 1;
        }
        print_update(done.update, "data:" + done.path);
    } else if (tool == "--tu-remove") {
        u32 removed = 0;
        if (!xbox360_content::remove_title_updates(drive->data, static_cast<u32>(std::strtoul(argv[3], nullptr, 16)), removed,
                                                   error) ||
            !tu::close_drive(*drive, error)) {
            std::fprintf(stderr, "remove failed: %s\n", error.c_str());
            return 1;
        }
        std::printf("%u removed\n", removed);
    } else {
        std::vector<xbox360_content::installed_update> found;
        std::vector<std::string> skipped;
        if (!xbox360_content::list_title_updates(drive->data, found, skipped, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
            return 1;
        }
        for (const xbox360_content::installed_update &u : found) print_update(u.update, "data:" + u.path);
        for (const std::string &s : skipped) std::printf("not a title update: %s\n", s.c_str());
        if (found.empty()) std::printf("no title updates on the drive\n");
    }
    const fatx::check_report r = drive->data.check();
    std::printf("data partition %s: %llu files, %llu folders\n", r.clean() ? "clean" : "PROBLEMS",
                static_cast<unsigned long long>(r.files), static_cast<unsigned long long>(r.directories));
    for (const std::string &m : r.messages) std::printf("    %s\n", m.c_str());
    return r.clean() ? 0 : 1;
}
