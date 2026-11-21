#include <algorithm>

#include "fatx.h"

namespace fatx {

namespace {

constexpr u32 max_depth = 64;

u32 le32(const u8 *p) { return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16 | static_cast<u32>(p[3]) << 24; }

} // namespace

struct volume::CHECKER {
    CHECKER(volume &owner, check_report &out) : v(owner), report(out), claimed(owner.clusters + 1, false) {}
    volume &v;
    check_report &report;
    std::vector<bool> claimed;

    void message(std::string text) {
        if (report.messages.size() < check_report::max_messages) report.messages.push_back(std::move(text));
    }

    void error(u64 &kind, std::string text) {
        ++kind;
        ++report.errors;
        message(std::move(text));
    }

    void note(std::string text) {
        ++report.notes;
        message("note: " + std::move(text));
    }

    bool walk(const std::string &path, u32 first, std::vector<u32> &out) {
        out.clear();
        if (first < 1 || first > v.clusters) {
            error(report.bad_chains, path + ": its first cluster " + std::to_string(first) + " is outside the volume");
            return false;
        }
        u32 at = first;
        for (;;) {
            if (claimed[at]) {
                error(report.cross_links, path + ": cluster " + std::to_string(at) + " belongs to another chain too");
                return false;
            }
            claimed[at] = true;
            out.push_back(at);
            u32 next = 0;
            if (!v.fat_get(at, next)) {
                error(report.bad_chains, path + ": the FAT could not be read");
                return false;
            }
            if (v.end_value(next)) return true;
            if (next == 0) {
                error(report.bad_chains, path + ": its chain runs into free cluster " + std::to_string(at));
                return false;
            }
            if (next > v.clusters) {
                error(report.bad_chains, path + ": cluster " + std::to_string(at) + " links outside the volume");
                return false;
            }
            at = next;
        }
    }

    void directory(const std::string &path, u32 first, u32 depth) {
        std::vector<u32> list;
        if (!walk(path.empty() ? "/" : path, first, list)) return;
        ++report.directories;
        std::vector<u8> cluster(v.cluster_size);
        std::vector<std::string> names;
        struct CHILD {
            std::string path;
            entry e;
        };
        std::vector<CHILD> children;
        bool ended = false;
        for (const u32 c : list) {
            if (ended) break;
            if (!v.io->read(v.cluster_offset(c), cluster)) {
                error(report.bad_entries, path + "/: a directory cluster could not be read");
                return;
            }
            for (u32 index = 0; index < v.cluster_size / entry_bytes && !ended; ++index) {
                const u8 *raw = cluster.data() + index * entry_bytes;
                if (raw[0] == 0xFF || raw[0] == 0x00) {
                    ended = true;
                    break;
                }
                if (raw[0] == 0xE5) continue;
                if (raw[0] > max_name) {
                    error(report.bad_entries, path + "/: an entry's name length is " + std::to_string(raw[0]));
                    continue;
                }
                entry e;
                e.name.assign(reinterpret_cast<const char *>(raw + 2), raw[0]);
                e.attributes = raw[1];
                e.first_cluster = le32(raw + 44);
                e.size = le32(raw + 48);
                const std::string child = path + "/" + e.name;
                if (!valid_name(e.name)) {
                    error(report.bad_entries, path + "/: an entry's name is not one FATX accepts");
                    continue;
                }
                bool duplicate = false;
                for (const std::string &n : names) duplicate |= same_name(n, e.name);
                if (duplicate) {
                    error(report.bad_entries, child + ": the name is there twice");
                    continue;
                }
                names.push_back(e.name);
                children.push_back({child, e});
            }
        }
        for (const CHILD &child : children) {
            const entry &e = child.e;
            if (e.directory()) {
                if (e.size) note(child.path + ": a directory with a size of " + std::to_string(e.size));
                if (!e.first_cluster) {
                    error(report.bad_entries, child.path + ": a directory with no clusters");
                    continue;
                }
                if (depth + 1 >= max_depth) {
                    error(report.bad_entries, child.path + ": the tree is too deep");
                    continue;
                }
                directory(child.path, e.first_cluster, depth + 1);
                continue;
            }
            ++report.files;
            if (!e.first_cluster) {
                if (e.size) error(report.bad_entries, child.path + ": a size of " + std::to_string(e.size) + " but no clusters");
                continue;
            }
            std::vector<u32> chain;
            if (!walk(child.path, e.first_cluster, chain)) continue;
            const u64 need = (static_cast<u64>(e.size) + v.cluster_size - 1) / v.cluster_size;
            if (chain.size() < need)
                error(report.bad_chains, child.path + ": " + std::to_string(chain.size()) + " clusters hold " +
                                             std::to_string(e.size) + " bytes");
            else if (chain.size() > need)
                note(child.path + ": " + std::to_string(chain.size()) + " clusters for " + std::to_string(e.size) +
                     " bytes");
        }
    }

    void run() {
        u32 media = 0;
        if (!v.fat_get(0, media)) {
            error(report.bad_chains, "the FAT could not be read");
            return;
        }
        if (media != (v.wide() ? 0xFFFFFFF8u : 0xFFF8u)) note("FAT entry 0 is " + std::to_string(media));
        directory("", v.root, 0);
        u64 lost = 0;
        u32 first_lost = 0;
        for (u32 c = 1; c <= v.clusters; ++c) {
            u32 value = 0;
            if (!v.fat_get(c, value)) {
                error(report.bad_chains, "the FAT could not be read");
                return;
            }
            const bool bad_mark = value == (v.wide() ? 0xFFFFFFF7u : 0xFFF7u);
            if (!value) {
                ++report.free_clusters;
                continue;
            }
            ++report.used_clusters;
            if (claimed[c] || bad_mark) continue;
            if (!lost++) first_lost = c;
        }
        if (lost) {
            report.lost_clusters = lost;
            message(std::to_string(lost) + " lost clusters, the first " + std::to_string(first_lost));
        }
    }
};

check_report volume::check() {
    check_report report;
    if (!io) {
        ++report.errors;
        report.messages.push_back("no volume is open");
        return report;
    }
    CHECKER checker(*this, report);
    checker.run();
    return report;
}

} // namespace fatx
