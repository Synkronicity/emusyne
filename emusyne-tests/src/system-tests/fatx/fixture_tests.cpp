#include <filesystem>

#include "helpers/fatx/xpr_icon.h"
#include "helpers/qcow2/qcow2_image.h"
#include "qcow2_host.h"

#include "support.h"

namespace fatx_test {

namespace {

// UTF-16LE text as ASCII, other characters as '?'.
std::string ascii(const std::vector<u8> &bytes) {
    std::string out;
    for (size_t n = 0; n + 1 < bytes.size(); n += 2) {
        const u32 c = u32(bytes[n]) | u32(bytes[n + 1]) << 8;
        if (c == 0xFEFF) continue;
        out += c < 0x80 ? static_cast<char>(c) : '?';
    }
    return out;
}

bool plausible(u32 stamp) {
    const fatx::date_time t = fatx::decode_time(stamp);
    return t.year >= 2001 && t.year <= 2040 && t.month >= 1 && t.month <= 12 && t.day >= 1 && t.day <= 31 &&
           t.hour < 24 && t.minute < 60 && t.second < 60;
}

} // namespace

// A disk the Xbox kernel wrote, read through a share-mode open that takes no locks and writes nothing.
int run_fixture(const std::string &path) {
    std::error_code exists_error;
    if (path.empty() || !std::filesystem::exists(path, exists_error)) {
        std::printf("fatx fixture: no disk at \"%s\": skipped\n", path.c_str());
        return skip_status;
    }
    std::string error;
    std::unique_ptr<qcow2::file_io> file = qcow2_host::open_file(path, false, error, true);
    if (!check(file != nullptr, "open " + path + ": " + error)) return finish("fixture");
    qcow2::image image;
    if (!check(image.open(std::move(file), path, qcow2_host::options(), error), "open the image: " + error))
        return finish("fixture");
    fatx::qcow2_io disk(image);
    for (const char letter : {'C', 'E', 'X', 'Y', 'Z'}) {
        fatx::volume v;
        if (!check(v.open_partition(disk, letter), std::string("open ") + letter + ": " + v.error())) continue;
        const fatx::check_report report = v.check();
        std::printf("%c: %llu files, %llu directories, %llu clusters used, %llu free, %llu errors, %llu lost, %llu notes\n",
                    letter, static_cast<unsigned long long>(report.files),
                    static_cast<unsigned long long>(report.directories),
                    static_cast<unsigned long long>(report.used_clusters),
                    static_cast<unsigned long long>(report.free_clusters),
                    static_cast<unsigned long long>(report.errors),
                    static_cast<unsigned long long>(report.lost_clusters), static_cast<unsigned long long>(report.notes));
        for (const std::string &line : report.messages) std::printf("  %s\n", line.c_str());
        if (letter == 'C' || letter == 'E') check(report.clean(), std::string(1, letter) + ": checks clean");
        check(v.free_clusters() == report.free_clusters, std::string(1, letter) + ": the free count");
    }
    fatx::volume e;
    if (!check(e.open_partition(disk, 'E'), "open E: " + e.error())) return finish("fixture");
    std::vector<fatx::entry> titles;
    check(e.list("UDATA", titles), "list E:/UDATA: " + e.error());
    bool whiplash = false, raw2 = false;
    for (const fatx::entry &title : titles) {
        if (!title.directory()) continue;
        std::vector<u8> meta;
        const std::string dir = "UDATA/" + title.name;
        const bool has_meta = e.read(dir + "/TitleMeta.xbx", meta);
        const std::string text = has_meta ? ascii(meta) : std::string("(no TitleMeta.xbx)");
        std::printf("UDATA/%s  %s  written %s\n", title.name.c_str(), text.c_str(),
                    fatx::time_text(title.stamps.written).c_str());
        check(title.name.size() == 8, "a title folder's name is 8 hex digits: " + title.name);
        whiplash |= text.find("TitleName=Whiplash") != std::string::npos;
        raw2 |= text.find("TitleName=WWE RAW2") != std::string::npos || text.find("TitleName=WWE Raw 2") != std::string::npos;
        // Its icons: every icon file the kernel's disk holds decodes.
        for (const char *icon_file : {"/TitleImage.xbx", "/SaveImage.xbx"}) {
            std::vector<u8> bytes;
            xbox_saves::icon image;
            if (e.read(dir + icon_file, bytes))
                check(xbox_saves::decode_xpr_icon(bytes, image) && image.width >= 32 && image.width <= 256,
                      dir + icon_file + " decodes");
        }
        std::vector<fatx::entry> saves;
        check(e.list(dir, saves), "list " + dir);
        for (const fatx::entry &save : saves) {
            if (!save.directory()) {
                std::printf("    %-42s %8u  %s\n", save.name.c_str(), save.size, fatx::time_text(save.stamps.written).c_str());
                continue;
            }
            std::vector<u8> save_meta;
            const bool has = e.read(dir + "/" + save.name + "/SaveMeta.xbx", save_meta);
            std::printf("    %s/  %s  created %s written %s\n", save.name.c_str(), has ? ascii(save_meta).c_str() : "(no SaveMeta.xbx)",
                        fatx::time_text(save.stamps.created).c_str(), fatx::time_text(save.stamps.written).c_str());
            check(plausible(save.stamps.created) && plausible(save.stamps.written), dir + "/" + save.name + ": plausible times");
            std::vector<u8> icon_bytes;
            xbox_saves::icon save_icon;
            if (e.read(dir + "/" + save.name + "/SaveImage.xbx", icon_bytes))
                check(xbox_saves::decode_xpr_icon(icon_bytes, save_icon), dir + "/" + save.name + "/SaveImage.xbx decodes");
            std::vector<fatx::entry> files;
            check(e.list(dir + "/" + save.name, files), "list the save");
            for (const fatx::entry &f : files) {
                std::printf("        %-38s %8u  %s\n", f.name.c_str(), f.size, fatx::time_text(f.stamps.written).c_str());
                std::vector<u8> bytes;
                check(f.directory() || e.read(dir + "/" + save.name + "/" + f.name, bytes), "read " + f.name);
                check(plausible(f.stamps.written), f.name + ": a plausible time");
            }
        }
    }
    check(whiplash, "Whiplash's saves are listed");
    check(raw2, "WWE Raw 2's saves are listed");
    // Each internal snapshot's disk, read only: its E: opens, checks clean and refuses writes.
    for (u32 n = 0; n < image.snapshots().size(); ++n) {
        fatx::qcow2_io view(image, n);
        fatx::volume snap;
        const std::string label = "snapshot " + image.snapshots()[n].id;
        if (!check(snap.open_partition(view, 'E'), label + ": open E: (" + snap.error() + ")")) continue;
        std::vector<fatx::entry> listed;
        const fatx::check_report report = snap.check();
        std::printf("%s: E: %llu files, %llu directories, clean %d\n", label.c_str(),
                    static_cast<unsigned long long>(report.files), static_cast<unsigned long long>(report.directories),
                    report.clean() ? 1 : 0);
        check(report.clean() && snap.list("", listed), label + ": E: checks clean and lists");
        check(!snap.writable() && !snap.make_directory("x", {}), label + ": read only");
    }
    return finish("fixture");
}

} // namespace fatx_test
