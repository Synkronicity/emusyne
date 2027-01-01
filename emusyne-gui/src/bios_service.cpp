#include "bios_service.h"
#include "app_settings.h"
#include "nanosha256.h"
#include "miniz.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <filesystem>
#include <string>
#include <vector>
#include <utility>
#include <unordered_map>
#include <set>
#include <map>
#include <tuple>
#include <chrono>
#include <fstream>
#include <algorithm>
#include <exception>
#include <optional>
#ifndef _WIN32
#include <csignal>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

static std::string join(const std::string &dir, std::string_view fname) {
    if (!dir.empty() && dir.back() == '/') return dir + std::string(fname);
    return dir + "/" + std::string(fname);
}

static bool is_directory(const std::string &path) { std::error_code ec; return fs::is_directory(path, ec); }
static bool is_file(const std::string &path) { std::error_code ec; return fs::is_regular_file(path, ec); }

static std::string sha256_file(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return {};

    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        SHA256_Update(&ctx, buf, n);
    fclose(f);

    uint8_t hash[32];
    SHA256_Final(hash, &ctx);
    char hex[65];
    for (i32 i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", hash[i]);
    hex[64] = '\0';
    return hex;
}

static bios_status check_status(const firmware_file_description &spec, const std::string &sha) {
    if (sha.empty()) return bios_status::missing;
    if (spec.sha256.empty()) return bios_status::unknown_hash;
    return firmware_hash_accepted(spec, sha) ? bios_status::ok : bios_status::bad_hash;
}

static std::string working_name(std::string_view filename) {
    std::string s(filename);
    auto dot = s.rfind('.');
    if (dot == std::string::npos)
        return s + "_working";
    return s.substr(0, dot) + "_working" + s.substr(dot);
}

static bool copy_file(const std::string &src, const std::string &dst)
{
    FILE *in = fopen(src.c_str(), "rb");
    if (!in) return false;
    FILE *out = fopen(dst.c_str(), "wb");
    if (!out) { fclose(in); return false; }

    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
        fwrite(buf, 1, n, out);

    fclose(in);
    fclose(out);
    return true;
}

static void *read_file_alloc(const std::string &path, size_t &size_out)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return nullptr;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return nullptr; }
    void *buf = malloc(static_cast<size_t>(sz));
    if (!buf) { fclose(f); return nullptr; }
    size_t rd = fread(buf, 1, static_cast<size_t>(sz), f);
    fclose(f);
    if (rd != static_cast<size_t>(sz)) { free(buf); return nullptr; }
    size_out = static_cast<size_t>(sz);
    return buf;
}

static std::string to_lower(std::string s)
{
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<u8>(c)));
    return s;
}

static std::string sha256_mem(const void *data, size_t len)
{
    SHA256_CTX ctx; SHA256_Init(&ctx);
    SHA256_Update(&ctx, static_cast<const uint8_t *>(data), len);
    uint8_t hash[32]; SHA256_Final(hash, &ctx);
    char hex[65];
    for (i32 i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", hash[i]);
    hex[64] = '\0';
    return hex;
}

struct ZipEntry {
    std::string name;
    std::string sha256;
    std::string archive;
    std::vector<uint8_t> data;
};

static bool ends_with_zip(const std::string &p)
{
    return p.size() >= 4 && to_lower(p.substr(p.size() - 4)) == ".zip";
}

static std::vector<ZipEntry> read_zip_entries(const std::string &zip_path, bool want_data)
{
    std::vector<ZipEntry> out;
    mz_zip_archive zip; memset(&zip, 0, sizeof(zip));
    if (!mz_zip_reader_init_file(&zip, zip_path.c_str(), 0)) return out;
    mz_uint n = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < n; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
        if (st.m_is_directory || st.m_is_encrypted || !st.m_is_supported) continue;
        size_t sz = 0;
        void *buf = mz_zip_reader_extract_to_heap(&zip, i, &sz, 0);
        if (!buf) continue;
        ZipEntry e;
        const char *nm = st.m_filename;
        for (const char *p = nm; *p; p++) if (*p == '/' || *p == '\\') nm = p + 1;
        e.name = nm;
        e.sha256 = sha256_mem(buf, sz);
        e.archive = zip_path;
        if (want_data) e.data.assign(static_cast<uint8_t *>(buf), static_cast<uint8_t *>(buf) + sz);
        mz_free(buf);
        out.push_back(std::move(e));
    }
    mz_zip_reader_end(&zip);
    return out;
}

static std::vector<ZipEntry> gather_zip_entries(const std::string &source, bool want_data)
{
    std::vector<ZipEntry> out;
    std::error_code ec;
    if (fs::is_regular_file(source, ec)) {
        if (ends_with_zip(source)) out = read_zip_entries(source, want_data);
        return out;
    }
    if (fs::is_directory(source, ec)) {
        for (fs::directory_iterator it(source, ec), end; it != end; it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            std::error_code fe;
            if (!it->is_regular_file(fe) || fe) continue;
            std::string p = it->path().string();
            if (!ends_with_zip(p)) continue;
            for (auto &z : read_zip_entries(p, want_data)) out.push_back(std::move(z));
        }
    }
    return out;
}

static const ZipEntry *find_zip_match(const std::vector<ZipEntry> &entries, const firmware_file_description &file) {
    if (!file.sha256.empty())
        for (const ZipEntry &e : entries) if (firmware_hash_accepted(file, e.sha256)) return &e;
    for (const ZipEntry &entry : entries)
        if (entry.name == file.filename) return &entry;
    return nullptr;
}

struct LooseEntry { std::string name; std::string sha256; std::string path; };

static std::vector<LooseEntry> gather_loose_entries(const std::string &dir)
{
    std::vector<LooseEntry> out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    const std::uintmax_t SIZE_CAP = 64ull * 1024 * 1024;
    for (fs::directory_iterator it(dir, ec), end; it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        std::error_code fe;
        if (!it->is_regular_file(fe) || fe) continue;
        std::string p = it->path().string();
        if (ends_with_zip(p)) continue;
        std::uintmax_t sz = it->file_size(fe);
        if (fe || sz == 0 || sz > SIZE_CAP) continue;
        LooseEntry e;
        e.name = it->path().filename().string();
        e.path = p;
        e.sha256 = sha256_file(p);
        out.push_back(std::move(e));
    }
    return out;
}

static const LooseEntry *find_loose_hash_match(const std::vector<LooseEntry> &entries,
    const firmware_file_description &file) {
    if (file.sha256.empty()) return nullptr;
    for (const LooseEntry &e : entries) if (firmware_hash_accepted(file, e.sha256)) return &e;
    return nullptr;
}

// A folder's path with the separators of the computer it is on: Windows takes both kinds, and the default folder was
// stored and shown with both (the user's folder with backslashes, then "/Documents/xbox360").
static std::string with_own_separators(std::string path)
{
#if defined(_WIN32)
    for (char &c : path)
        if (c == '/') c = '\\';
#endif
    return path;
}

std::string bios_default_dir(const char *slug)
{
#if defined(_WIN32)
    const char *home = getenv("USERPROFILE");
#else
    const char *home = getenv("HOME");
#endif
    if (!home || !home[0]) home = ".";
    return with_own_separators(std::string(home) + "/Documents/" + slug);
}

std::string bios_get_dir(jsm::systems sys, const AppSettings &s)
{
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(sys);
    if (!mode || !mode->firmware) return {};
    const std::string directory_id(mode->firmware->directory_id);
    std::string stored = s.get_bios_dir(directory_id.c_str());
    return stored.empty() ? bios_default_dir(directory_id.c_str()) : with_own_separators(stored);
}

void bios_set_dir(jsm::systems sys, const char *dir, AppSettings &s)
{
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(sys);
    if (!mode || !mode->firmware) return;
    const std::string directory_id(mode->firmware->directory_id);
    s.set_bios_dir(directory_id.c_str(), dir);
}

bios_sources bios_get_sources(jsm::systems sys, const AppSettings &s)
{
    bios_sources out;
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(sys);
    if (!mode || !mode->firmware) return out;
    out.dir = bios_get_dir(sys, s);
    const std::string directory_id(mode->firmware->directory_id);
    for (const firmware_file_description &file : mode->firmware->files) {
        firmware_file_location where;
        where.path = s.get_bios_file(directory_id.c_str(), file.filename, &where.member);
        if (!where.path.empty()) out.files.emplace(std::string(file.filename), std::move(where));
    }
    return out;
}

std::vector<std::pair<std::string, firmware_file_location>> bios_files_in(jsm::systems sys, const std::string &path)
{
    std::vector<std::pair<std::string, firmware_file_location>> out;
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(sys);
    if (!mode || !mode->firmware) return out;
    if (ends_with_zip(path)) {
        const std::vector<ZipEntry> entries = read_zip_entries(path, false);
        for (const firmware_file_description &file : mode->firmware->files)
            if (const ZipEntry *z = find_zip_match(entries, file)) out.push_back({std::string(file.filename), {path, z->name}});
        return out;
    }
    const std::string sha = sha256_file(path);
    for (const firmware_file_description &file : mode->firmware->files)
        if (!file.sha256.empty() && firmware_hash_accepted(file, sha)) out.push_back({std::string(file.filename), {path, {}}});
    if (out.empty() && mode->firmware->files.size() == 1)
        out.push_back({std::string(mode->firmware->files[0].filename), {path, {}}});
    return out;
}

firmware_file_location bios_file_location(const firmware_file_description &file, const std::string &picked)
{
    firmware_file_location where{picked, {}};
    if (ends_with_zip(picked)) {
        const std::vector<ZipEntry> entries = read_zip_entries(picked, false);
        if (const ZipEntry *z = find_zip_match(entries, file)) where.member = z->name;
    }
    return where;
}

namespace {

std::string parent_folder(const std::string &path)
{
    std::string parent = fs::path(path).parent_path().string();
    return parent.empty() ? std::string(".") : parent;
}

const ZipEntry *find_zip_member(const std::vector<ZipEntry> &entries, const firmware_file_description &file,
    const std::string &member) {
    if (!member.empty())
        for (const ZipEntry &e : entries)
            if (e.name == member) return &e;
    return find_zip_match(entries, file);
}

struct firmware_found {
    std::string path;
    std::string working;
    std::string working_dir;
    const ZipEntry *member{};
    bool own{};
};

struct firmware_reader {
    const bios_sources &sources;
    bool want_data;
    bool is_dir;
    std::optional<std::vector<ZipEntry>> folder_zips;
    std::optional<std::vector<LooseEntry>> loose;
    std::map<std::string, std::vector<ZipEntry>> own_zips;

    firmware_reader(const bios_sources &s, bool data) : sources(s), want_data(data), is_dir(is_directory(s.dir)) {}

    const std::vector<ZipEntry> &folder_zip_entries() {
        if (!folder_zips) folder_zips = gather_zip_entries(sources.dir, want_data);
        return *folder_zips;
    }
    const std::vector<LooseEntry> &loose_entries() {
        if (!loose) loose = is_dir ? gather_loose_entries(sources.dir) : std::vector<LooseEntry>{};
        return *loose;
    }
    const std::vector<ZipEntry> &own_zip(const std::string &path) {
        auto it = own_zips.find(path);
        if (it == own_zips.end()) it = own_zips.emplace(path, read_zip_entries(path, want_data)).first;
        return it->second;
    }

    std::vector<firmware_found> candidates(const firmware_file_description &file, bool &own_missing) {
        std::vector<firmware_found> out;
        own_missing = false;
        if (auto it = sources.files.find(std::string(file.filename)); it != sources.files.end()) {
            const firmware_file_location &where = it->second;
            if (ends_with_zip(where.path) && is_file(where.path)) {
                if (const ZipEntry *z = find_zip_member(own_zip(where.path), file, where.member))
                    out.push_back({where.path, {}, {}, z, true});
            } else if (is_file(where.path)) {
                firmware_found f{where.path, {}, parent_folder(where.path), nullptr, true};
                if (file.writable && is_file(join(f.working_dir, working_name(file.filename))))
                    f.working = join(f.working_dir, working_name(file.filename));
                out.push_back(std::move(f));
            }
            own_missing = out.empty();
            // The file chosen for it (Settings > BIOS) is the one: no search of the folder.
            if (!own_missing) return out;
        }
        if (is_dir) {
            firmware_found f{{}, {}, sources.dir, nullptr, false};
            if (file.writable && is_file(join(sources.dir, working_name(file.filename))))
                f.working = join(sources.dir, working_name(file.filename));
            if (is_file(join(sources.dir, file.filename))) f.path = join(sources.dir, file.filename);
            else if (const LooseEntry *l = find_loose_hash_match(loose_entries(), file)) f.path = l->path;
            else f.path = f.working;
            if (!f.path.empty()) out.push_back(std::move(f));
        }
        // The folder's zips, last: reading them inflates and hashes every member, so only for a file
        // not found as itself.
        if (out.empty())
            if (const ZipEntry *z = find_zip_match(folder_zip_entries(), file))
                out.push_back({z->archive, {}, {}, z, false});
        return out;
    }
};

}

std::vector<BIOSCheckResult> bios_check(jsm::systems sys, const bios_sources &sources,
    const resolved_machine_configuration *configuration) {
    std::vector<BIOSCheckResult> out;
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(sys);
    if (!mode || !mode->firmware) return out;

    firmware_reader reader(sources, false);
    for (const firmware_file_description &file : mode->firmware->files) {
        if (configuration && !configuration_dependencies_match(file.dependencies, *configuration)) continue;
        BIOSCheckResult r{&file, bios_status::missing, {}};
        const std::vector<firmware_found> places = reader.candidates(file, r.own_location_missing);
        if (!places.empty()) {
            const firmware_found &f = places.front();
            r.sha256_actual = f.member ? f.member->sha256 : sha256_file(f.working.empty() ? f.path : f.working);
            if (!r.sha256_actual.empty()) {
                r.found = f.member ? f.path + " (" + f.member->name + ")" : f.path;
                r.own_location = f.own;
            }
        }
        r.status = check_status(file, r.sha256_actual);
        out.push_back(r);
    }
    return out;
}

bool bios_ok_to_launch(jsm::systems sys, const bios_sources &sources, const resolved_machine_configuration *configuration) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(sys);
    if (!mode || !mode->firmware) return true;
    auto results = bios_check(sys, sources, configuration);
    for (auto &r : results)
        if (!r.file->optional && r.status == bios_status::missing)
            return false;
    return true;
}

bool bios_load(jsm::systems sys, const bios_sources &sources, multi_file_set &mfs,
    std::vector<std::string> &working_paths_out, const resolved_machine_configuration *configuration) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(sys);
    if (!mode || !mode->firmware) return true;

    firmware_reader reader(sources, true);
    bool all_required_ok = true;
    std::set<std::string> added_names;

    auto add_buf = [&](std::string_view name, const std::string &origin, const uint8_t *data, size_t sz) {
        const std::string filename(name);
        mfs.add_from_buf(filename.c_str(), origin.c_str(), data, sz);
        added_names.insert(filename);
    };
    auto add_file = [&](std::string_view name, const std::string &path, const std::string &origin) {
        size_t sz = 0;
        void *buf = read_file_alloc(path, sz);
        if (!buf) return false;
        add_buf(name, origin, static_cast<const uint8_t *>(buf), sz);
        free(buf);
        return true;
    };

    for (const firmware_file_description &file : mode->firmware->files) {
        if (configuration && !configuration_dependencies_match(file.dependencies, *configuration)) continue;
        bool loaded = false;
        bool own_missing = false;
        std::string work_path;
        for (const firmware_found &f : reader.candidates(file, own_missing)) {
            const std::string origin = f.member ? (f.own ? f.path : sources.dir) : (f.own ? f.working_dir : sources.dir);
            if (f.member) {
                if (f.member->data.empty()) continue;
                add_buf(file.filename, origin, f.member->data.data(), f.member->data.size());
                loaded = true;
            } else if (!file.writable) {
                loaded = add_file(file.filename, f.path, origin);
            } else {
                const std::string work = join(f.working_dir, working_name(file.filename));
                if (!is_file(work) && f.path != work && !copy_file(f.path, work))
                    printf("\nWARN: could not create working copy %s", work.c_str());
                if (is_file(work) && add_file(file.filename, work, origin)) {
                    loaded = true;
                    work_path = work;
                }
            }
            if (loaded) break;
        }
        if (!loaded && !file.optional) {
            printf("\nERROR GETTING FILE %.*s", static_cast<i32>(file.filename.size()), file.filename.data());
            all_required_ok = false;
        }
        if (file.writable) working_paths_out.push_back(work_path);
    }

    auto add_extras = [&](const std::vector<ZipEntry> &entries, bool own) {
        for (const ZipEntry &z : entries) {
            if (z.data.empty() || added_names.count(z.name)) continue;
            bool canon = false;
            for (const firmware_file_description &file : mode->firmware->files) {
                if (!file.sha256.empty() && firmware_hash_accepted(file, z.sha256) &&
                    added_names.count(std::string(file.filename))) {
                    canon = true;
                    break;
                }
            }
            if (!canon) add_buf(z.name, own ? z.archive : sources.dir, z.data.data(), z.data.size());
        }
    };
    // Files the catalog doesn't name only for a system that takes them (allow_unknown: a Neo Geo's or a
    // 32X's BIOS set); for the rest, a zip in the BIOS folder (an Xbox dashboard's files) isn't firmware.
    if (mode->firmware->allow_unknown) {
        add_extras(reader.folder_zip_entries(), false);
        for (const auto &[path, entries] : reader.own_zips) add_extras(entries, true);
    }

    return all_required_ok;
}

BiosScan::~BiosScan()
{
    cancel.store(true);
    if (th.joinable()) th.join();
}

void BiosScan::start(const std::string &root)
{
    if (running.load()) return;
    if (th.joinable()) th.join();
    cancel.store(false); finished.store(false);
    hashed.store(0); total.store(0);
    taken = false;
    { std::lock_guard<std::mutex> lk(mtx); matches.clear(); cur.clear(); }
    running.store(true);
    th = std::thread(&BiosScan::run, this, root);
}

f32 BiosScan::progress() const
{
    size_t t = total.load();
    return t ? static_cast<f32>(hashed.load()) / static_cast<f32>(t) : 0.0f;
}

std::string BiosScan::current_file()
{
    std::lock_guard<std::mutex> lk(mtx);
    return cur;
}

std::vector<BiosScanMatch> BiosScan::take_results()
{
    taken = true;
    std::lock_guard<std::mutex> lk(mtx);
    return std::move(matches);
}

void BiosScan::run(std::string root)
{
    struct known_firmware {
        jsm::systems system;
        std::string_view directory_id;
        const firmware_file_description *file;
        std::string_view mode_label;
    };
    std::unordered_map<std::string, std::vector<known_firmware>> by_hash;
    std::set<std::tuple<std::string, std::string_view, std::string_view>> listed;
    for (const core_family_description *family : get_hardware_catalog().core_families()) {
        for (const core_mode_description &mode : family->modes) {
            if (!mode.firmware) continue;
            for (const firmware_file_description &file : mode.firmware->files) {
                if (file.sha256.empty()) continue;
                std::vector<std::string_view> accepted{file.sha256};
                accepted.insert(accepted.end(), file.alternate_sha256.begin(), file.alternate_sha256.end());
                for (const std::string_view known : accepted) {
                    std::string hash = to_lower(std::string(known));
                    if (!listed.insert({hash, mode.firmware->directory_id, file.filename}).second) continue;
                    by_hash[std::move(hash)].push_back({
                        mode.system,
                        mode.firmware->directory_id,
                        &file,
                        mode.label,
                    });
                }
            }
        }
    }

    const std::uintmax_t SIZE_CAP = 64ull * 1024 * 1024;
    std::vector<fs::path> cand;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (cancel.load()) break;
        if (ec) { ec.clear(); continue; }
        std::error_code fe;
        if (!it->is_regular_file(fe) || fe) continue;
        std::uintmax_t sz = it->file_size(fe);
        if (fe || sz == 0 || sz > SIZE_CAP) continue;
        cand.push_back(it->path());
    }
    total.store(cand.size());

    std::map<std::pair<std::string, std::string>, size_t> recorded;
    std::map<std::string, std::vector<std::string>> zip_members;
    auto record = [&](BiosScanMatch m) {
        std::lock_guard<std::mutex> lk(mtx);
        const auto key = std::make_pair(m.directory_id, m.filename);
        auto it = recorded.find(key);
        if (it == recorded.end()) {
            recorded.emplace(key, matches.size());
            matches.push_back(std::move(m));
        } else if (!matches[it->second].member.empty() && m.member.empty()) {
            matches[it->second] = std::move(m);
        }
    };
    auto match = [&](const known_firmware &k, const std::string &path, const std::string &member, const char *extra) {
        record({
            k.system,
            std::string(k.directory_id),
            std::string(k.file->filename),
            std::string(k.mode_label) + " / " +
                std::string(k.file->label.empty() ? k.file->filename : k.file->label) + extra,
            path,
            member,
        });
    };
    for (const fs::path &p : cand) {
        if (cancel.load()) break;
        // A name the narrow ANSI path conversion cannot represent, a Hebrew or emoji file name,
        // throws from .string().
        try {
            { std::lock_guard<std::mutex> lk(mtx); cur = p.filename().string(); }
            if (ends_with_zip(p.string())) {
                char in_zip[300]; snprintf(in_zip, sizeof(in_zip), "  (in %s)", p.filename().string().c_str());
                const std::vector<ZipEntry> entries = read_zip_entries(p.string(), false);
                bool any = false;
                for (const ZipEntry &z : entries) {
                    auto mit = by_hash.find(z.sha256);
                    if (mit == by_hash.end()) continue;
                    for (const known_firmware &k : mit->second) match(k, p.string(), z.name, in_zip);
                    any = true;
                }
                if (any)
                    for (const ZipEntry &z : entries) zip_members[p.string()].push_back(z.name);
            } else {
                auto mit = by_hash.find(to_lower(sha256_file(p.string())));
                if (mit != by_hash.end())
                    for (const known_firmware &k : mit->second) match(k, p.string(), {}, "");
            }
        } catch (const std::exception &) {
        }
        hashed.fetch_add(1);
    }

    if (!cancel.load()) {
        std::vector<BiosScanMatch> found;
        { std::lock_guard<std::mutex> lk(mtx); found = matches; }
        for (const core_family_description *family : get_hardware_catalog().core_families()) {
            for (const core_mode_description &mode : family->modes) {
                if (!mode.firmware) continue;
                const std::string directory_id(mode.firmware->directory_id);
                for (const firmware_file_description &file : mode.firmware->files) {
                    const std::string filename(file.filename);
                    if (!file.sha256.empty() || recorded.count({directory_id, filename})) continue;
                    for (const BiosScanMatch &sibling : found) {
                        if (sibling.directory_id != directory_id) continue;
                        BiosScanMatch m{mode.system, directory_id, filename,
                            std::string(mode.label) + " / " + std::string(file.label.empty() ? file.filename : file.label),
                            {}, {}};
                        try {
                            if (sibling.member.empty()) {
                                const std::string beside = join(parent_folder(sibling.path), filename);
                                if (!is_file(beside)) continue;
                                m.path = beside;
                            } else {
                                const std::vector<std::string> &names = zip_members[sibling.path];
                                if (std::find(names.begin(), names.end(), filename) == names.end()) continue;
                                m.path = sibling.path;
                                m.member = filename;
                                m.label += "  (in " + fs::path(sibling.path).filename().string() + ")";
                            }
                        } catch (const std::exception &) {
                            continue;
                        }
                        record(std::move(m));
                        break;
                    }
                }
            }
        }
    }

    finished.store(true);
    running.store(false);
}

i32 bios_scan_apply(const std::vector<BiosScanMatch> &matches, AppSettings &s)
{
    std::set<std::pair<std::string, std::string>> placed;
    for (const BiosScanMatch &m : matches) {
        s.set_bios_file(m.directory_id.c_str(), m.filename, m.path.c_str(), m.member.c_str());
        placed.insert({m.directory_id, m.filename});
    }
    std::set<jsm::systems> systems;
    for (const core_family_description *family : get_hardware_catalog().core_families())
        for (const core_mode_description &mode : family->modes) {
            if (!mode.firmware) continue;
            for (const firmware_file_description &file : mode.firmware->files)
                if (placed.count({std::string(mode.firmware->directory_id), std::string(file.filename)})) {
                    systems.insert(mode.system);
                    break;
                }
        }
    return static_cast<i32>(systems.size());
}

namespace {

struct DlMember { const char *archive_path; const char *canonical_name; const char *sha256; uint64_t size; };
struct DlDirect { const char *url; const char *canonical_name; const char *sha256; uint64_t size; };
struct DlSource {
    jsm::systems sys;
    const char *url;
    const char *archive_sha256;
    uint64_t archive_size;
    std::vector<DlMember> members;
    std::vector<DlDirect> direct_files;
    const char *attribution;
};

const DlSource DL_SOURCES[] = {
    {jsm::systems::PC386,
      "https://downloads.sourceforge.net/project/bochs/bochs/3.0/bochs-3.0.tar.gz",
      "cb6f542b51f35a2cc9206b2a980db5602b7cd1b7cf2e4ed4f116acd5507781aa",
      5680930,
      {
        {"bochs-3.0/bios/BIOS-bochs-legacy", "BIOS-bochs-legacy",
          "14173b7ec1892b521a84d9c53fbc8922c8c8a6077835de88b38b951781ecb89f", 65536},
      },
      {
        // 0.9d honors Award's 350-line mode request; 0.9c left it at 400 lines.
        {"https://raw.githubusercontent.com/bochs-emu/VGABIOS/12d978bd86fe88ee6b8620b0f1e91c7fb81bc2e6/vgabios/VGABIOS-lgpl-latest.bin",
          "VGABIOS-lgpl-latest.bin",
          "157ee2e631c429114e48a8051c029ee79f1dc5adae59dd18178a6c6673c7cf37", 32768},
      },
      "Bochs BIOS + VGA BIOS -- (C) the Bochs project, LGPL. Downloaded from the official "
      "Bochs release on SourceForge and the VGABIOS 0.9d upstream commit; not bundled or redistributed by Jocasta."},
};

const DlSource *find_dl_source(jsm::systems sys)
{
    if (jsm::pc_system(sys)) sys = jsm::systems::PC386;
    for (const DlSource &s : DL_SOURCES) if (s.sys == sys) return &s;
    return nullptr;
}

std::string sh_quote(const std::string &s)
{
    std::string out = "'";
    for (char c : s) { if (c == '\'') out += "'\\''"; else out += c; }
    out += "'";
    return out;
}

} // namespace

bool bios_download_available(jsm::systems sys) { return find_dl_source(sys) != nullptr; }

std::string bios_download_attribution(jsm::systems sys)
{
    const DlSource *s = find_dl_source(sys);
    return s ? s->attribution : std::string();
}

BiosDownload::~BiosDownload()
{
    cancel_flag.store(true);
    if (th.joinable()) th.join();
}

void BiosDownload::start(jsm::systems sys, const std::string &dest_dir)
{
    if (running.load()) return;
    if (th.joinable()) th.join();
    cancel_flag.store(false);
    running.store(true);
    th = std::thread(&BiosDownload::run, this, sys, dest_dir);
}

void BiosDownload::cancel() { cancel_flag.store(true); }

void BiosDownload::reset()
{
    if (running.load()) return;
    done_flag.store(false); ok.store(false); phase_v.store(0);
    std::lock_guard<std::mutex> lk(mtx); err.clear();
}

f32 BiosDownload::progress() const
{
    switch (static_cast<bios_dl_phase>(phase_v.load())) {
    case bios_dl_phase::downloading: {
        uint64_t tot = bytes_total.load();
        f32 f = tot ? std::min(0.98f, static_cast<f32>(bytes_done.load()) / static_cast<f32>(tot)) : 0.0f;
        return f * 0.85f;
    }
    case bios_dl_phase::verifying: return 0.90f;
    case bios_dl_phase::installing: return 0.96f;
    case bios_dl_phase::done: return 1.0f;
    default: return 0.0f;
    }
}

std::string BiosDownload::status_text()
{
    switch (static_cast<bios_dl_phase>(phase_v.load())) {
    case bios_dl_phase::downloading: {
        uint64_t d = bytes_done.load(), t = bytes_total.load();
        char buf[64];
        if (t) snprintf(buf, sizeof(buf), "Downloading... %.1f / %.1f MB", d / 1e6, t / 1e6);
        else snprintf(buf, sizeof(buf), "Downloading...");
        return buf;
    }
    case bios_dl_phase::verifying: return "Verifying checksum...";
    case bios_dl_phase::installing: return "Extracting and installing...";
    case bios_dl_phase::done: return "Done.";
    case bios_dl_phase::error: return "Failed.";
    default: return "";
    }
}

std::string BiosDownload::error_text()
{
    std::lock_guard<std::mutex> lk(mtx);
    return err;
}

void BiosDownload::run(jsm::systems sys, std::string dest_dir)
{
    done_flag.store(false); ok.store(false);
    { std::lock_guard<std::mutex> lk(mtx); err.clear(); }
    bytes_done.store(0); bytes_total.store(0);
    phase_v.store(static_cast<i32>(bios_dl_phase::downloading));

    auto fail = [&](const std::string &m) {
        { std::lock_guard<std::mutex> lk(mtx); err = m; }
        phase_v.store(static_cast<i32>(bios_dl_phase::error));
        ok.store(false); done_flag.store(true); running.store(false);
    };

    const DlSource *src = find_dl_source(sys);
    if (!src) { fail("No known download source for this system."); return; }

    std::error_code ec;
    fs::path tmp_dir = fs::temp_directory_path(ec) /
        ("jocasta_biosdl_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
    fs::create_directories(tmp_dir, ec);
    fs::path tarball = tmp_dir / "download.tmp";
    fs::path pidfile = tmp_dir / "curl.pid";

    uint64_t total_size = src->archive_size;
    for (const DlDirect &d : src->direct_files) total_size += d.size;
    bytes_total.store(total_size);

    const char *curl_flags = "-fsSL --retry 3 --retry-delay 2 --connect-timeout 15";

    auto download_to = [&](const char *url, const fs::path &output, uint64_t completed) {
        fs::remove(pidfile, ec);
        fs::remove(output, ec);
#ifndef _WIN32
        std::string cmd = "sh -c " + sh_quote(
            "echo $$ > " + sh_quote(pidfile.string()) +
            "; exec curl " + curl_flags + " -o " + sh_quote(output.string()) + " " + sh_quote(url));
#else
        std::string cmd = std::string("curl ") + curl_flags + " -o " + sh_quote(output.string()) + " " + sh_quote(url);
#endif

        std::atomic<bool> curl_done{false};
        std::atomic<i32> curl_rc{-1};
        std::thread curl_thread([&]() { curl_rc.store(system(cmd.c_str())); curl_done.store(true); });

        while (!curl_done.load()) {
            if (cancel_flag.load()) {
#ifndef _WIN32
                std::ifstream pf(pidfile);
                long pid = 0; pf >> pid;
                if (pid > 0) kill(static_cast<pid_t>(pid), SIGTERM);
#endif
                curl_thread.join();
                return false;
            }
            std::error_code sec;
            auto sz = fs::file_size(output, sec);
            if (!sec) bytes_done.store(completed + static_cast<uint64_t>(sz));
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
        }
        curl_thread.join();
        return curl_rc.load() == 0 && !cancel_flag.load();
    };

    auto download_failed = [&]() {
        fs::remove_all(tmp_dir, ec);
        if (cancel_flag.load()) {
            phase_v.store(0);
            ok.store(false); done_flag.store(true); running.store(false);
        } else {
            fail("Download failed (network error, or curl is not installed).");
        }
    };

    if (!download_to(src->url, tarball, 0)) { download_failed(); return; }

    std::error_code sec;
    if (fs::file_size(tarball, sec) != src->archive_size || sec ||
        sha256_file(tarball.string()) != src->archive_sha256) {
        fs::remove_all(tmp_dir, ec);
        fail("Downloaded archive did not match the expected size and checksum -- discarded, nothing installed.");
        return;
    }

    uint64_t completed = src->archive_size;
    bytes_done.store(completed);
    std::vector<std::pair<fs::path, const char *>> install_files;
    for (size_t i = 0; i < src->direct_files.size(); ++i) {
        const DlDirect &d = src->direct_files[i];
        fs::path downloaded = tmp_dir / ("direct_" + std::to_string(i));
        if (!download_to(d.url, downloaded, completed)) { download_failed(); return; }
        sec.clear();
        if (fs::file_size(downloaded, sec) != d.size || sec ||
            sha256_file(downloaded.string()) != d.sha256) {
            fs::remove_all(tmp_dir, ec);
            fail(std::string("Downloaded file '") + d.canonical_name +
                 "' did not match the expected size and checksum -- discarded, nothing installed.");
            return;
        }
        completed += d.size;
        bytes_done.store(completed);
        install_files.emplace_back(downloaded, d.canonical_name);
    }

    phase_v.store(static_cast<i32>(bios_dl_phase::verifying));
    std::string extract_cmd = "tar -xzf " + sh_quote(tarball.string()) + " -C " + sh_quote(tmp_dir.string());
    for (const DlMember &m : src->members) extract_cmd += " " + sh_quote(m.archive_path);
    if (system(extract_cmd.c_str()) != 0) {
        fs::remove_all(tmp_dir, ec);
        fail("Could not extract the downloaded archive.");
        return;
    }

    for (const DlMember &m : src->members) {
        fs::path extracted = tmp_dir / m.archive_path;
        sec.clear();
        auto sz = fs::file_size(extracted, sec);
        if (sec || sz != m.size || sha256_file(extracted.string()) != m.sha256) {
            fs::remove_all(tmp_dir, ec);
            fail(std::string("Extracted file '") + m.canonical_name + "' did not match the expected checksum.");
            return;
        }
        install_files.emplace_back(extracted, m.canonical_name);
    }

    if (cancel_flag.load()) {
        fs::remove_all(tmp_dir, ec);
        phase_v.store(0);
        ok.store(false); done_flag.store(true); running.store(false);
        return;
    }

    phase_v.store(static_cast<i32>(bios_dl_phase::installing));
    fs::create_directories(dest_dir, ec);
    for (const auto &[source, canonical_name] : install_files) {
        if (!copy_file(source.string(), join(dest_dir, canonical_name))) {
            fs::remove_all(tmp_dir, ec);
            fail(std::string("Could not write '") + canonical_name + "' into the BIOS directory.");
            return;
        }
    }

    fs::remove_all(tmp_dir, ec);
    phase_v.store(static_cast<i32>(bios_dl_phase::done));
    ok.store(true); done_flag.store(true); running.store(false);
}
