#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "game_content.h"
#include "helpers/fatx/xbox360_content.h"
#include "xbox360_game_content.h"
#include "xbox360_save_backups.h"

// Xbox 360 drives and game content without the GUI (xbox360_game_content, game_content): the drive's
// volumes, the title updates and downloads on it, the game content library, and XboxUnity's listing.
namespace {

namespace gc = xbox360_game_content;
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

void print_content(const xbox360_content::content_info &c, const std::string &where) {
    const std::string what = c.title_update() ? version_text(c.source_version) + " -> " + version_text(c.target_version)
                             : c.title()      ? std::string(c.content_type == xbox360_content::CT_demo ? "demo" : "arcade title") + " \"" +
                                                    c.display_name + "\" (" + c.licenses.text() + ")"
                                              : "download \"" + c.display_name + "\"";
    std::printf("%s  %s  %10llu bytes  %s  \"%s\"  %s\n", hex8(c.title_id).c_str(), what.c_str(),
                static_cast<unsigned long long>(c.size), hex_digest(c.content_id).c_str(), c.title_name.c_str(), where.c_str());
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

i32 check_volume(fatx::volume &v) {
    const fatx::check_report r = v.check();
    std::printf("data partition %s: %llu files, %llu folders\n", r.clean() ? "clean" : "PROBLEMS",
                static_cast<unsigned long long>(r.files), static_cast<unsigned long long>(r.directories));
    for (const std::string &m : r.messages) std::printf("    %s\n", m.c_str());
    return r.clean() ? 0 : 1;
}

} // namespace

i32 run_x360_tu_tool(i32 argc, char **argv) {
    if (argc < 3) return -1;
    const std::string tool = argv[1];
    std::string error;
    if (tool == "--x360-fatx-ls" || tool == "--x360-fatx-check") {
        const std::unique_ptr<gc::opened_drive> image = gc::open_image(argv[2], false, error);
        if (!image) {
            std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
            return 1;
        }
        if (tool == "--x360-fatx-check") {
            i32 status = 0;
            for (const fatx::xbox360_partition &p : fatx::xbox360_partitions) {
                if (argc > 3 && !fatx::same_name(p.name, argv[3])) continue;
                fatx::volume v;
                if (!v.open_xbox360_partition(*image->io, p.name)) {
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
        if (!v.open_xbox360_partition(*image->io, part) || !v.list(path, entries)) {
            std::fprintf(stderr, "%s:%s: %s\n", part.c_str(), path.c_str(), v.error().c_str());
            return 1;
        }
        for (const fatx::entry &e : entries)
            std::printf("%s %02x %10u  %s  %s%s\n", e.directory() ? "d" : "-", e.attributes, e.size,
                        fatx::time_text(e.stamps.written, v.epoch()).c_str(), e.name.c_str(), e.directory() ? "/" : "");
        return 0;
    }
    if (tool == "--x360-fatx-saves") {
        const auto drive = gc::open_drive(argv[2], false, error);
        std::vector<std::string> done;
        namespace sb = xbox360_save_backups;
        const std::string root = argc > 3 ? argv[3] : "";
        if (!drive || root.empty() || !sb::back_up(drive->data, root, std::time(nullptr), done, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[2], root.empty() ? "a folder for the backups is needed" : error.c_str());
            return 1;
        }
        for (const std::string &line : done) std::printf("%s\n", line.c_str());
        for (const sb::backup &b : sb::list(root)) {
            std::string why;
            std::printf("%s  %s  %zu files, %llu KB, %s\n", b.when.c_str(), b.game.c_str(), b.files.size(), static_cast<unsigned long long>(b.bytes() >> 10),
                        sb::on_drive_whole(drive->data, b, why) ? "whole on the drive" : why.c_str());
        }
        return 0;
    }
    if (tool == "--tu-disc") {
        xbox360_content::execution x;
        if (!gc::disc_title(argv[2], x, error)) {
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
        xbox360_content::content_info c;
        if (!gc::read_package(argv[2], bytes, c, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
            return 1;
        }
        print_content(c, "hashes checked");
        return 0;
    }
    if (tool == "--tu-library") {
        std::vector<gc::library_item> items;
        std::vector<std::string> skipped;
        if (!gc::list_library(argv[2], items, skipped)) return 1;
        std::string folder;
        for (const gc::library_item &item : items) {
            if (item.game_folder != folder) {
                folder = item.game_folder;
                std::printf("%s\n", folder.c_str());
            }
            print_content(item.info, std::filesystem::path(item.path).filename().string());
        }
        for (u32 title = 0; const gc::library_item &item : items) {
            if (item.info.title_id == title) continue;
            title = item.info.title_id;
            const gc::wanted w = gc::wanted_for(argv[2], items, title);
            std::printf("%s on the drive at play: update %s; %zu downloads on, %zu off\n", hex8(title).c_str(),
                        w.update ? w.update->info.file_name.c_str() : "none", w.downloads.size(), w.downloads_off.size());
        }
        for (const std::string &s : skipped) std::printf("not handled: %s\n", s.c_str());
        return 0;
    }
    if (tool == "--tu-unity") {
        // A listing saved from XboxUnity (TitleUpdateInfo.php) read as the GUI reads it.
        std::ifstream in(argv[2]);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<gc::xboxunity::offer> offers;
        if (!gc::xboxunity::parse_listing(text, offers, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
            return 1;
        }
        for (const gc::xboxunity::offer &o : offers)
            std::printf("media %s  TU %u  id %s  %llu KiB  base %s  %s  %s  %s\n", hex8(o.media_id).c_str(), o.number,
                        o.id.c_str(), static_cast<unsigned long long>(o.kib), o.base_version.c_str(), o.uploaded.c_str(),
                        o.content_id.c_str(), o.name.c_str());
        return 0;
    }
    if (tool == "--tu-add") {
        // A package into the library (argv[2]), into its game's folder.
        if (argc < 4) return -1;
        std::vector<u8> bytes;
        xbox360_content::content_info c;
        gc::library_item kept;
        if (!gc::read_package(argv[3], bytes, c, error) ||
            !gc::add_to_library(argv[2], bytes, std::filesystem::path(argv[3]).filename().string(), kept, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[3], error.c_str());
            return 1;
        }
        print_content(kept.info, kept.path);
        return 0;
    }
    if (tool == "--tu-sync") {
        // HDD DISC LIBRARY: the disc's title brought in line on the drive, as before a 360 starts.
        if (argc < 5) return -1;
        std::vector<std::string> done;
        if (!gc::sync_for_disc(argv[2], argv[3], argv[4], done, error)) {
            std::fprintf(stderr, "sync failed: %s\n", error.c_str());
            return 1;
        }
        for (const std::string &line : done) std::printf("%s\n", line.c_str());
        if (done.empty()) std::printf("nothing to change\n");
        std::unique_ptr<gc::opened_drive> drive = gc::open_drive(argv[2], false, error);
        return drive ? check_volume(drive->data) : 1;
    }
    const bool writes = tool == "--tu-install" || tool == "--tu-remove";
    if (tool != "--tu-list" && !writes) return -1;
    if (writes && argc < 4) return -1;
    std::unique_ptr<gc::opened_drive> drive = gc::open_drive(argv[2], writes, error);
    if (!drive) {
        std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
        return 1;
    }
    if (tool == "--tu-install") {
        std::vector<u8> bytes;
        xbox360_content::content_info c;
        xbox360_content::installed_content done;
        if (!gc::read_package(argv[3], bytes, c, error) ||
            !xbox360_content::install_content(drive->data, bytes, std::filesystem::path(argv[3]).filename().string(),
                                              gc::now_stamps(), done, error) ||
            !gc::close_drive(*drive, error)) {
            std::fprintf(stderr, "install failed: %s\n", error.c_str());
            return 1;
        }
        print_content(done.info, "data:" + done.path);
    } else if (tool == "--tu-remove") {
        u32 removed = 0;
        if (!xbox360_content::remove_title_updates(drive->data, static_cast<u32>(std::strtoul(argv[3], nullptr, 16)), removed,
                                                   error) ||
            !gc::close_drive(*drive, error)) {
            std::fprintf(stderr, "remove failed: %s\n", error.c_str());
            return 1;
        }
        std::printf("%u removed\n", removed);
    } else {
        std::vector<xbox360_content::installed_content> found;
        std::vector<std::string> skipped;
        if (!xbox360_content::list_content(drive->data, found, skipped, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
            return 1;
        }
        for (const xbox360_content::installed_content &c : found) print_content(c.info, "data:" + c.path);
        for (const std::string &s : skipped) std::printf("not handled: %s\n", s.c_str());
        if (found.empty()) std::printf("no title updates or downloads on the drive\n");
    }
    return check_volume(drive->data);
}
