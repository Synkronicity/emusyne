#include <algorithm>
#include <map>

#include "support.h"

namespace fatx_test {

namespace {

// The model: every path (upper case) with what it should hold.
struct NODE {
    std::string name; // as the volume keeps it
    bool directory{};
    std::vector<u8> bytes;
    fatx::times stamps;
    u8 attributes{};
};
using model_map = std::map<std::string, NODE>;

std::string upper(std::string text) {
    for (char &c : text)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    return text;
}

std::string parent_of(const std::string &path) {
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string leaf_of(const std::string &path) {
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool has_children(const model_map &model, const std::string &key) {
    const std::string prefix = key + "/";
    const auto it = model.lower_bound(prefix);
    return it != model.end() && it->first.compare(0, prefix.size(), prefix) == 0;
}

bool parent_is_directory(const model_map &model, const std::string &key) {
    const std::string parent = parent_of(key);
    if (parent.empty()) return true;
    const auto it = model.find(parent);
    return it != model.end() && it->second.directory;
}

const char *const names[]{"a", "B", "save", "TitleMeta.xbx", "SaveMeta.xbx", "4d530004", "x y", "Long name of forty-two characters exactly"};

// A path of one to three names from the pool, in random case.
std::string random_path(rng &r) {
    std::string path;
    const u32 depth = 1 + r.below(3);
    for (u32 n = 0; n < depth; ++n) {
        std::string name = names[r.below(std::size(names))];
        if (r.below(4) == 0) name = upper(name);
        path += (n ? "/" : "") + name;
    }
    return path;
}

// Mostly a path that is there, or a new name in a directory that is there, in random case; else any
// path from the pool.
std::string pick_path(const model_map &model, rng &r) {
    const u32 roll = r.below(10);
    if (roll < 3 || model.empty()) return random_path(r);
    auto it = model.begin();
    std::advance(it, r.below(static_cast<u32>(model.size())));
    std::string path = it->first;
    if (roll < 6) {
        if (!it->second.directory) path = parent_of(path);
        path += (path.empty() ? "" : "/") + std::string(names[r.below(std::size(names))]);
    }
    for (char &c : path)
        if (c >= 'A' && c <= 'Z' && r.below(2)) c = static_cast<char>(c + 32);
    return path;
}

bool full_error(const std::string &error) {
    return error == "the volume is full" || error == "the directory is full";
}

bool matches(fatx::volume &v, const model_map &model, const std::string &label) {
    std::vector<tree_item> items;
    if (!check(read_tree(v, "", items), label + ": read the tree: " + v.error())) return false;
    bool good = check(items.size() == model.size(), label + ": " + std::to_string(items.size()) + " items, the model " +
                                                        std::to_string(model.size()));
    for (const tree_item &item : items) {
        const auto it = model.find(upper(item.path));
        if (!check(it != model.end(), label + ": " + item.path + " is not in the model")) {
            good = false;
            continue;
        }
        const NODE &n = it->second;
        good &= check(leaf_of(item.path) == n.name, label + ": " + item.path + " spelled " + n.name);
        good &= check(item.e.directory() == n.directory, label + ": " + item.path + " kind");
        good &= check(item.e.stamps.created == n.stamps.created && item.e.stamps.written == n.stamps.written &&
                          item.e.stamps.accessed == n.stamps.accessed,
                      label + ": " + item.path + " times");
        if (!n.directory) {
            good &= check(item.bytes == n.bytes, label + ": " + item.path + " bytes");
            good &= check(item.e.attributes == n.attributes, label + ": " + item.path + " attributes");
        }
    }
    return good;
}

bool run_sequence(u64 seed, u64 size, u32 sector_bytes, u32 spc, u32 steps) {
    rng r(seed);
    memory_volume m(size, sector_bytes, spc);
    fatx::volume &v = m.v;
    model_map model;
    const u32 cluster = v.cluster_bytes();
    const std::string run = "seed " + std::to_string(seed);
    for (u32 step = 0; step < steps; ++step) {
        const std::string path = pick_path(model, r);
        const std::string key = upper(path);
        const auto it = model.find(key);
        const bool exists = it != model.end();
        const fatx::times t{static_cast<u32>(r.next()), static_cast<u32>(r.next()), static_cast<u32>(r.next())};
        const std::string label = run + " step " + std::to_string(step);
        bool ok = false, expect = false;
        std::string what;
        switch (r.below(9)) {
        case 0: {
            what = "mkdir " + path;
            expect = parent_is_directory(model, key) && (!exists || it->second.directory);
            ok = v.make_directory(path, t);
            if (ok && !exists) model[key] = {leaf_of(path), true, {}, t, fatx::A_directory};
            break;
        }
        case 1:
        case 2: {
            const u32 length = r.below(4) == 0 ? 0 : r.below(cluster * (v.cluster_count() < 64 ? 12 : 5));
            std::vector<u8> bytes(length);
            for (u8 &b : bytes) b = static_cast<u8>(r.next());
            const u8 attributes = static_cast<u8>(r.below(2) ? fatx::A_archive : 0);
            what = "write " + path + " " + std::to_string(length);
            expect = parent_is_directory(model, key) && (!exists || !it->second.directory);
            ok = v.write_file(path, bytes, t, attributes);
            if (ok) model[key] = {exists ? it->second.name : leaf_of(path), false, bytes, t, attributes};
            break;
        }
        case 3: {
            const u32 length = r.below(cluster * 4);
            what = "truncate " + path + " " + std::to_string(length);
            expect = exists && !it->second.directory;
            ok = v.truncate(path, length, t.written);
            if (ok) {
                it->second.bytes.resize(length, 0);
                it->second.stamps.written = t.written;
            }
            break;
        }
        case 4: {
            what = "remove " + path;
            expect = exists && !has_children(model, key);
            ok = v.remove(path);
            if (ok) model.erase(key);
            break;
        }
        case 5: {
            what = "remove tree " + path;
            expect = exists;
            ok = v.remove_tree(path);
            if (ok) {
                const std::string prefix = key + "/";
                for (auto n = model.begin(); n != model.end();)
                    n = (n->first == key || n->first.compare(0, prefix.size(), prefix) == 0) ? model.erase(n)
                                                                                                : std::next(n);
            }
            break;
        }
        case 6: {
            std::string name = names[r.below(std::size(names))];
            if (r.below(3) == 0) name = upper(name);
            const std::string parent = parent_of(key);
            const std::string target = (parent.empty() ? "" : parent + "/") + upper(name);
            what = "rename " + path + " to " + name;
            expect = exists && (target == key || !model.count(target));
            ok = v.rename(path, name);
            if (ok) {
                // The node and everything below it move to the new key.
                std::vector<std::pair<std::string, NODE>> moved;
                const std::string prefix = key + "/";
                for (auto n = model.begin(); n != model.end();) {
                    if (n->first == key || n->first.compare(0, prefix.size(), prefix) == 0) {
                        moved.emplace_back(target + n->first.substr(key.size()), n->second);
                        n = model.erase(n);
                    } else
                        ++n;
                }
                for (auto &[k, node] : moved) {
                    if (k == target) node.name = name;
                    model[k] = node;
                }
            }
            break;
        }
        case 7: {
            what = "set times " + path;
            expect = exists;
            ok = v.set_times(path, t);
            if (ok) it->second.stamps = t;
            break;
        }
        default: {
            what = "read " + path;
            expect = exists;
            std::vector<fatx::entry> listed;
            std::vector<u8> bytes;
            if (exists && it->second.directory) {
                ok = v.list(path, listed);
            } else {
                ok = v.read(path, bytes);
                if (ok) check(bytes == it->second.bytes, label + ": " + what + " bytes");
            }
            break;
        }
        }
        if (ok != expect && !(expect && !ok && full_error(v.error()))) {
            check(false, label + ": " + what + (ok ? " worked" : " failed: " + v.error()));
            return false;
        }
        const fatx::check_report report = v.check();
        if (!check(report.clean() && !report.notes, label + ": " + what + ": the checker found problems")) {
            for (const std::string &line : report.messages) std::fprintf(stderr, "  %s\n", line.c_str());
            return false;
        }
        if (!check(v.free_clusters() == report.free_clusters, label + ": the free count")) return false;
        // Every few steps the volume is opened again from its bytes and compared whole.
        if (step % 16 == 15 || step + 1 == steps) {
            fatx::volume again;
            if (!check(again.open(m.io, 0, m.bytes.size(), sector_bytes), label + ": reopen")) return false;
            if (!matches(again, model, label)) return false;
            if (!check(again.free_clusters() == report.free_clusters, label + ": the free count after reopening"))
                return false;
        }
    }
    return true;
}

} // namespace

int run_model(bool long_run) {
    const u32 seeds = long_run ? 400 : 40;
    const u32 steps = long_run ? 600 : 200;
    for (u32 seed = 1; seed <= seeds; ++seed) {
        // FATX16 with small clusters (8 entries a directory cluster), a nearly full one, and FATX32.
        if (!run_sequence(seed, u64(1) << 20, 512, 1, steps)) break;
        if (!run_sequence(seed + 100000, u64(20) << 10, 512, 1, steps)) break;
        if (seed % 4 == 1 && !run_sequence(seed + 200000, u64(33) << 20, 512, 1, steps)) break;
    }
    return finish(long_run ? "model-long" : "model");
}

} // namespace fatx_test
