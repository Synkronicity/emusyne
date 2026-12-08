#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "helpers/fatx/xbox_content.h"
#include "helpers/int.h"
#include "xbox_game_content.h"
#include "xbox_save_files.h"

// An Xbox's downloadable content and title updates without the GUI (xbox_content, xbox_game_content): a
// ContentMeta.xbx described, what a disk's E: holds, the game content library's Xbox folders, and a disk
// brought in line with the library.
namespace {

namespace gc = xbox_game_content;

std::string hex_digest(const sha1::digest &d) {
    std::string out;
    char two[3];
    for (const u8 b : d) std::snprintf(two, sizeof two, "%02X", b), out += two;
    return out;
}

void print_meta(const xbox_content::content_meta &m, const std::string &where, const char *state) {
    u64 bytes = 0;
    for (const xbox_content::content_file &f : m.files) bytes += f.size;
    std::printf("%08X  \"%s\"  %zu files, %llu bytes  %s  %s%s\n", m.title_id, m.name.c_str(), m.files.size(),
                static_cast<unsigned long long>(bytes), hex_digest(m.content_id).substr(0, 16).c_str(), where.c_str(), state);
}

bool console_key(const std::string &disk, xbox_saves::key16 &key) {
    const xbox_save_files::signing keys = xbox_save_files::signing_for_disk(disk, {});
    if (!keys.console) {
        std::fprintf(stderr, "%s: the console is not known (no EEPROM in %s.nvram)\n", disk.c_str(), disk.c_str());
        return false;
    }
    key = keys.kernel_hdd_key;
    return true;
}

} // namespace

i32 run_xbox_content_tool(i32 argc, char **argv) {
    if (argc < 3) return -1;
    const std::string tool = argv[1];
    std::string error;
    if (tool == "--xbox-content-meta") {
        std::ifstream in(argv[2], std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        xbox_content::content_meta m;
        if (!xbox_content::read_meta(bytes, m, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
            return 1;
        }
        const char *state = "";
        xbox_saves::key16 key{};
        if (argc > 3) {
            if (!console_key(argv[3], key)) return 1;
            state = xbox_content::signed_for(bytes, key) ? "  (signed for this disk's console)" : "  (signed for another console)";
        }
        print_meta(m, argv[2], state);
        for (const xbox_content::content_file &f : m.files)
            std::printf("    %u  %-24s %12llu bytes  %s\n", f.index, f.name.c_str(), static_cast<unsigned long long>(f.size),
                        hex_digest(f.hash).c_str());
        return 0;
    }
    if (tool == "--xbox-content-library") {
        std::vector<gc::library_item> items;
        std::vector<std::string> skipped;
        if (!gc::list_library(argv[2], items, skipped)) return 1;
        std::string folder;
        for (const gc::library_item &item : items) {
            if (item.game_folder != folder) std::printf("%s\n", (folder = item.game_folder).c_str());
            print_meta(item.meta, item.choice_name, item.update ? "  (update)" : "");
        }
        for (const u32 title : gc::titles_of(items)) {
            const gc::wanted w = gc::wanted_for(argv[2], items, title);
            std::printf("%08X on the disk at play: update %s; %zu content on, %zu off\n", title,
                        w.update ? w.update->choice_name.c_str() : "none", w.content.size(), w.content_off.size());
        }
        for (const std::string &s : skipped) std::printf("not handled: %s\n", s.c_str());
        return 0;
    }
    if (tool == "--xbox-content-add") {
        if (argc < 4) return -1;
        gc::library_item kept;
        if (!gc::add_folder(argv[2], argv[3], argc > 4 ? argv[4] : "", kept, error)) {
            std::fprintf(stderr, "%s: %s\n", argv[3], error.c_str());
            return 1;
        }
        print_meta(kept.meta, kept.folder, "");
        return 0;
    }
    if (tool == "--xbox-content-sync") {
        // X.qcow2 LIBRARY: every title the library holds brought in line on the disk, as before an Xbox starts.
        if (argc < 4) return -1;
        std::vector<std::string> done;
        if (!gc::sync_disk(argv[2], argv[3], done, error)) {
            std::fprintf(stderr, "sync failed: %s\n", error.c_str());
            return 1;
        }
        for (const std::string &line : done) std::printf("%s\n", line.c_str());
        if (done.empty()) std::printf("nothing to change\n");
    }
    if (tool != "--xbox-content-list" && tool != "--xbox-content-sync" && tool != "--xbox-content-keep") return -1;
    const bool keep = tool == "--xbox-content-keep";
    if (keep && argc < 5) return -1;
    xbox_saves::key16 key{};
    const bool known = console_key(argv[2], key);
    std::unique_ptr<xbox_save_files::opened_disk> disk = xbox_save_files::open_disk(argv[2], false, error);
    if (!disk) {
        std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
        return 1;
    }
    std::vector<xbox_content::installed_content> found;
    std::vector<std::string> skipped;
    if (!xbox_content::list_installed(disk->e, known ? &key : nullptr, found, skipped, error)) {
        std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
        return 1;
    }
    if (keep) {
        // X.qcow2 TDATA/<title>/$c/<offer> LIBRARY [TITLE NAME]: content on E: copied into the library.
        for (const xbox_content::installed_content &c : found) {
            const std::string wanted = argv[3];
            if (!fatx::same_name(c.folder, wanted) &&
                !(c.folder.size() > wanted.size() && c.folder[c.folder.size() - wanted.size() - 1] == '/' &&
                  fatx::same_name(c.folder.substr(c.folder.size() - wanted.size()), wanted)))
                continue;
            gc::library_item kept;
            if (!gc::keep_from_disk(disk->e, c, argv[4], argc > 5 ? argv[5] : "", kept, error)) {
                std::fprintf(stderr, "%s: %s\n", c.folder.c_str(), error.c_str());
                return 1;
            }
            print_meta(kept.meta, kept.folder, "");
            return 0;
        }
        std::fprintf(stderr, "%s: no content there\n", argv[3]);
        return 1;
    }
    for (const xbox_content::installed_content &c : found)
        print_meta(c.meta, "E:/" + c.folder, !known ? "" : c.signed_here ? "  signed here" : "  SIGNED FOR ANOTHER CONSOLE");
    for (const std::string &s : skipped) std::printf("not handled: %s\n", s.c_str());
    if (found.empty()) std::printf("no content or updates on E:\n");
    const fatx::check_report r = disk->e.check();
    std::printf("E: %s: %llu files, %llu folders\n", r.clean() ? "clean" : "PROBLEMS", static_cast<unsigned long long>(r.files),
                static_cast<unsigned long long>(r.directories));
    return r.clean() ? 0 : 1;
}
