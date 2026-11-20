#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

#include "nanosha256.h"

#include "xbox_saves.h"

namespace xbox_saves {

namespace {

constexpr u32 max_depth = 16;

bool hex_digits(std::string_view text, size_t count) {
    if (text.size() != count) return false;
    for (const char c : text)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    return true;
}

bool title_id_name(std::string_view name) { return hex_digits(name, 8); }

std::string upper(std::string text) {
    for (char &c : text)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    return text;
}

void append_utf8(std::string &out, u32 c) {
    if (c < 0x80)
        out += static_cast<char>(c);
    else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

std::string hex8(u32 v) {
    char text[16];
    std::snprintf(text, sizeof text, "%08x", v);
    return text;
}

std::string hex2(u8 v) {
    char text[8];
    std::snprintf(text, sizeof text, "%02x", v);
    return text;
}

bool parse_hex(std::string_view text, u32 &out) {
    if (text.empty() || text.size() > 8) return false;
    out = 0;
    for (const char c : text) {
        u32 d;
        if (c >= '0' && c <= '9') d = static_cast<u32>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<u32>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = static_cast<u32>(c - 'A' + 10);
        else return false;
        out = out << 4 | d;
    }
    return true;
}

bool parse_decimal(std::string_view text, u64 &out) {
    if (text.empty() || text.size() > 19) return false;
    out = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        out = out * 10 + static_cast<u64>(c - '0');
    }
    return true;
}

std::string_view word(std::string_view line, size_t &at) {
    while (at < line.size() && line[at] == ' ') ++at;
    const size_t start = at;
    while (at < line.size() && line[at] != ' ') ++at;
    return line.substr(start, at - start);
}

std::string rest(std::string_view line, size_t at) {
    while (at < line.size() && line[at] == ' ') ++at;
    return std::string(line.substr(std::min(at, line.size())));
}

std::string one_line(std::string text) {
    for (char &c : text)
        if (c == '\n' || c == '\r') c = ' ';
    return text;
}

std::string entry_line(const set_entry &e) {
    std::string line = e.directory ? "d " : "f ";
    line += hex2(e.attributes) + " " + hex8(e.stamps.created) + " " + hex8(e.stamps.written) + " " +
            hex8(e.stamps.accessed) + " ";
    if (!e.directory) line += std::to_string(e.size) + " " + (e.sha256.empty() ? std::string("-") : e.sha256) + " ";
    return line + e.path;
}

bool walk_tree(fatx::volume &volume, const std::string &dir, u32 depth, std::vector<set_entry> &out,
               const file_sink &sink, std::string &error) {
    if (depth > max_depth) {
        error = dir + " is nested too deeply";
        return false;
    }
    std::vector<fatx::entry> entries;
    if (!volume.list(dir, entries)) {
        error = dir + ": " + volume.error();
        return false;
    }
    for (const fatx::entry &e : entries) {
        if (!fatx::valid_name(e.name)) continue;
        set_entry item;
        item.directory = e.directory();
        item.attributes = e.attributes;
        item.stamps = e.stamps;
        item.path = dir + "/" + e.name;
        if (item.directory) {
            out.push_back(item);
            if (!walk_tree(volume, item.path, depth + 1, out, sink, error)) return false;
            continue;
        }
        std::vector<u8> bytes;
        if (!volume.read(item.path, bytes)) {
            error = item.path + ": " + volume.error();
            return false;
        }
        item.size = e.size;
        item.sha256 = sha256_hex(bytes);
        out.push_back(item);
        if (sink && !sink(item, bytes)) {
            if (error.empty()) error = item.path + " could not be kept";
            return false;
        }
    }
    return true;
}

void tree_totals(fatx::volume &volume, const std::string &dir, u32 depth, save_info &out) {
    if (depth > max_depth) return;
    std::vector<fatx::entry> entries;
    if (!volume.list(dir, entries)) return;
    for (const fatx::entry &e : entries) {
        out.newest = std::max(out.newest, e.stamps.written);
        if (e.directory()) {
            if (fatx::valid_name(e.name)) tree_totals(volume, dir + "/" + e.name, depth + 1, out);
            continue;
        }
        out.bytes += e.size;
        ++out.files;
    }
}

std::string read_meta(fatx::volume &volume, const std::string &path, const char *key) {
    fatx::entry e;
    std::vector<u8> bytes;
    if (!volume.stat(path, e) || e.directory() || e.size > 65536 || !volume.read(path, bytes)) return {};
    return meta_value(bytes, key);
}

icon read_icon(fatx::volume &volume, const std::string &path) {
    icon out;
    fatx::entry e;
    std::vector<u8> bytes;
    if (volume.stat(path, e) && !e.directory() && e.size <= (static_cast<u32>(1) << 20) && volume.read(path, bytes))
        static_cast<void>(decode_xpr_icon(bytes, out));
    return out;
}

std::vector<std::string> split(std::string_view path) {
    std::vector<std::string> names;
    size_t at = 0;
    while (at <= path.size()) {
        size_t end = path.find('/', at);
        if (end == std::string_view::npos) end = path.size();
        if (end > at) names.emplace_back(path.substr(at, end - at));
        at = end + 1;
    }
    return names;
}

std::string join(const std::vector<std::string> &names, size_t from, size_t to) {
    std::string out;
    for (size_t n = from; n < to && n < names.size(); ++n) out += (out.empty() ? "" : "/") + names[n];
    return out;
}

} // namespace

std::string sha256_hex(std::span<const u8> bytes) {
    SHA256_CTX context;
    SHA256_Init(&context);
    SHA256_Update(&context, bytes.data(), bytes.size());
    u8 hash[32];
    SHA256_Final(hash, &context);
    std::string out;
    for (const u8 b : hash) out += hex2(b);
    return out;
}

std::string meta_value(std::span<const u8> text, std::string_view key) {
    std::string decoded;
    size_t at = 0;
    if (text.size() >= 2 && text[0] == 0xFF && text[1] == 0xFE) at = 2;
    for (; at + 1 < text.size(); at += 2) {
        u32 c = static_cast<u32>(text[at]) | static_cast<u32>(text[at + 1]) << 8;
        if (!c) break;
        if (c >= 0xD800 && c < 0xDC00 && at + 3 < text.size()) {
            const u32 low = static_cast<u32>(text[at + 2]) | static_cast<u32>(text[at + 3]) << 8;
            if (low >= 0xDC00 && low < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                at += 2;
            }
        }
        if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        append_utf8(decoded, c);
    }
    size_t line = 0;
    while (line < decoded.size()) {
        size_t end = decoded.find('\n', line);
        if (end == std::string::npos) end = decoded.size();
        std::string_view text_line(decoded.data() + line, end - line);
        while (!text_line.empty() && (text_line.back() == '\r' || text_line.back() == ' ')) text_line.remove_suffix(1);
        if (text_line.size() > key.size() && text_line.compare(0, key.size(), key) == 0 && text_line[key.size()] == '=')
            return std::string(text_line.substr(key.size() + 1));
        line = end + 1;
    }
    return {};
}

bool list_titles(fatx::volume &volume, std::vector<title_info> &out, std::string &error, bool icons) {
    out.clear();
    std::map<std::string, title_info> titles;
    std::vector<fatx::entry> listed;
    fatx::entry top;
    if (volume.stat("UDATA", top) && top.directory()) {
        if (!volume.list("UDATA", listed)) {
            error = "UDATA: " + volume.error();
            return false;
        }
        for (const fatx::entry &title : listed) {
            if (!title.directory() || !title_id_name(title.name)) continue;
            title_info &info = titles[upper(title.name)];
            info.id = title.name;
            const std::string dir = "UDATA/" + title.name;
            info.name = read_meta(volume, dir + "/TitleMeta.xbx", "TitleName");
            icon title_save_image;
            if (icons) {
                info.image = read_icon(volume, dir + "/TitleImage.xbx");
                title_save_image = read_icon(volume, dir + "/SaveImage.xbx");
            }
            std::vector<fatx::entry> saves;
            if (!volume.list(dir, saves)) continue;
            for (const fatx::entry &save : saves) {
                if (!save.directory() || !fatx::valid_name(save.name)) continue;
                save_info s;
                s.id = save.name;
                s.stamps = save.stamps;
                s.newest = save.stamps.written;
                s.name = read_meta(volume, dir + "/" + save.name + "/SaveMeta.xbx", "Name");
                tree_totals(volume, dir + "/" + save.name, 0, s);
                if (icons) {
                    s.image = read_icon(volume, dir + "/" + save.name + "/SaveImage.xbx");
                    if (!s.image.valid()) s.image = title_save_image.valid() ? title_save_image : info.image;
                }
                info.saves.push_back(std::move(s));
            }
            std::sort(info.saves.begin(), info.saves.end(),
                      [](const save_info &a, const save_info &b) { return a.newest > b.newest; });
        }
    }
    if (volume.stat("TDATA", top) && top.directory() && volume.list("TDATA", listed)) {
        for (const fatx::entry &title : listed) {
            if (!title.directory() || !title_id_name(title.name)) continue;
            title_info &info = titles[upper(title.name)];
            if (info.id.empty()) info.id = title.name;
            info.title_data = true;
            save_info totals;
            tree_totals(volume, "TDATA/" + title.name, 0, totals);
            info.title_data_bytes = totals.bytes;
        }
    }
    for (auto &[key, info] : titles) out.push_back(std::move(info));
    std::sort(out.begin(), out.end(), [](const title_info &a, const title_info &b) {
        if (a.name.empty() != b.name.empty()) return b.name.empty();
        return a.name != b.name ? a.name < b.name : a.id < b.id;
    });
    return true;
}

std::string save_set::content_id() const {
    std::string all;
    for (const set_entry &e : entries) all += entry_line(e) + "\n";
    return sha256_hex({reinterpret_cast<const u8 *>(all.data()), all.size()});
}

u32 save_set::newest() const {
    u32 latest = 0;
    for (const set_entry &e : entries) latest = std::max(latest, e.stamps.written);
    return latest;
}

std::string save_set::text() const {
    std::string out = "emusyne-xbox-save 1\n";
    out += "title " + title_id + "\n";
    if (!title_name.empty()) out += "title-name " + one_line(title_name) + "\n";
    for (const set_save &s : saves) out += "save " + s.id + (s.name.empty() ? "" : " " + one_line(s.name)) + "\n";
    out += std::string("title-data ") + (title_data ? "yes" : "no") + "\n";
    out += "console " + (console.empty() ? std::string("unknown") : one_line(console)) + "\n";
    if (!source.empty()) out += "source " + one_line(source) + "\n";
    out += "captured " + std::to_string(captured) + "\n";
    if (!reason.empty()) out += "reason " + one_line(reason) + "\n";
    if (signatures_title) out += signatures_console ? "signatures title-console\n" : "signatures title\n";
    for (const set_entry &e : entries) out += entry_line(e) + "\n";
    for (const set_signature &s : signatures)
        out += std::string("s ") + (s.where.kind == SK_console ? "console " : "roamable ") + std::to_string(s.where.at) +
               " " + std::to_string(s.where.from) + " " + std::to_string(s.where.bytes) + " " + s.path + "\n";
    return out;
}

bool save_set::parse(std::string_view text, save_set &out, std::string &error) {
    out = {};
    size_t at = 0;
    bool first = true;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        size_t pos = 0;
        const std::string_view key = word(line, pos);
        if (first) {
            u64 version = 0;
            if (key != "emusyne-xbox-save" || !parse_decimal(word(line, pos), version) || !version) {
                error = "it is not an Emusyne save manifest";
                return false;
            }
            first = false;
            continue;
        }
        if (key == "title") out.title_id = std::string(word(line, pos));
        else if (key == "title-name") out.title_name = rest(line, pos);
        else if (key == "save") {
            set_save s;
            s.id = std::string(word(line, pos));
            s.name = rest(line, pos);
            out.saves.push_back(std::move(s));
        } else if (key == "title-data") out.title_data = word(line, pos) == "yes";
        else if (key == "console") {
            out.console = rest(line, pos);
            if (out.console == "unknown") out.console.clear();
        } else if (key == "source") out.source = rest(line, pos);
        else if (key == "captured") {
            u64 seconds = 0;
            if (parse_decimal(word(line, pos), seconds)) out.captured = static_cast<i64>(seconds);
        } else if (key == "reason") out.reason = rest(line, pos);
        else if (key == "signatures") {
            const std::string_view keys = word(line, pos);
            out.signatures_title = keys == "title" || keys == "title-console";
            out.signatures_console = keys == "title-console";
        } else if (key == "s") {
            set_signature sig;
            const std::string_view kind = word(line, pos);
            u64 at = 0, from = 0, bytes = 0;
            const bool ok = (kind == "roamable" || kind == "console") && parse_decimal(word(line, pos), at) &&
                            parse_decimal(word(line, pos), from) && parse_decimal(word(line, pos), bytes) &&
                            at <= 0xFFFFFFFFull && from <= 0xFFFFFFFFull && bytes <= 0xFFFFFFFFull;
            sig.path = rest(line, pos);
            sig.where = {kind == "console" ? SK_console : SK_roamable, static_cast<u32>(at), static_cast<u32>(from),
                         static_cast<u32>(bytes)};
            if (ok && !sig.path.empty()) out.signatures.push_back(std::move(sig));
        }
        else if (key == "d" || key == "f") {
            set_entry e;
            e.directory = key == "d";
            u32 attributes = 0;
            bool ok = parse_hex(word(line, pos), attributes) && attributes <= 0xFF &&
                      parse_hex(word(line, pos), e.stamps.created) && parse_hex(word(line, pos), e.stamps.written) &&
                      parse_hex(word(line, pos), e.stamps.accessed);
            e.attributes = static_cast<u8>(attributes);
            if (ok && !e.directory) {
                u64 size = 0;
                ok = parse_decimal(word(line, pos), size) && size <= 0xFFFFFFFFull;
                e.size = static_cast<u32>(size);
                const std::string_view hash = word(line, pos);
                if (hash != "-") {
                    ok = ok && hex_digits(hash, 64);
                    e.sha256 = std::string(hash);
                }
            }
            e.path = rest(line, pos);
            if (!ok || e.path.empty()) {
                error = "a line of the manifest is damaged: " + std::string(line.substr(0, 80));
                return false;
            }
            out.entries.push_back(std::move(e));
        }
    }
    if (first || !title_id_name(out.title_id)) {
        error = first ? "the manifest is empty" : "the manifest names no title";
        return false;
    }
    std::erase_if(out.signatures, [&](const set_signature &sig) {
        return std::none_of(out.entries.begin(), out.entries.end(), [&](const set_entry &e) {
            return !e.directory && e.path == sig.path && fits(sig.where, e.size);
        });
    });
    return true;
}

bool gather(fatx::volume &volume, const gather_request &request, save_set &out, const file_sink &sink,
            std::string &error) {
    out = {};
    out.title_id = request.title_id;
    out.title_data = request.title_data;
    if (!title_id_name(request.title_id)) {
        error = "\"" + request.title_id + "\" is not a title id";
        return false;
    }
    if (request.saves) {
        fatx::entry title;
        const std::string title_dir = "UDATA/" + request.title_id;
        if (!volume.stat(title_dir, title) || !title.directory()) {
            error = "there are no saves for " + request.title_id;
            return false;
        }
        const std::string dir = "UDATA/" + title.name;
        out.title_id = title.name;
        out.title_name = read_meta(volume, dir + "/TitleMeta.xbx", "TitleName");
        set_entry top;
        top.directory = true;
        top.attributes = title.attributes;
        top.stamps = title.stamps;
        top.path = dir;
        out.entries.push_back(top);
        std::vector<fatx::entry> listed;
        if (!volume.list(dir, listed)) {
            error = dir + ": " + volume.error();
            return false;
        }
        for (const fatx::entry &e : listed) {
            if (e.directory() || !fatx::valid_name(e.name)) continue;
            std::vector<u8> bytes;
            set_entry item;
            item.attributes = e.attributes;
            item.stamps = e.stamps;
            item.path = dir + "/" + e.name;
            if (!volume.read(item.path, bytes)) {
                error = item.path + ": " + volume.error();
                return false;
            }
            item.size = e.size;
            item.sha256 = sha256_hex(bytes);
            out.entries.push_back(item);
            if (sink && !sink(item, bytes)) {
                if (error.empty()) error = item.path + " could not be kept";
                return false;
            }
        }
        std::vector<bool> found(request.save_ids.size(), false);
        for (const fatx::entry &e : listed) {
            if (!e.directory() || !fatx::valid_name(e.name)) continue;
            bool wanted = request.save_ids.empty();
            for (size_t n = 0; n < request.save_ids.size(); ++n)
                if (fatx::same_name(request.save_ids[n], e.name)) wanted = found[n] = true;
            if (!wanted) continue;
            set_entry save;
            save.directory = true;
            save.attributes = e.attributes;
            save.stamps = e.stamps;
            save.path = dir + "/" + e.name;
            out.entries.push_back(save);
            out.saves.push_back({e.name, read_meta(volume, save.path + "/SaveMeta.xbx", "Name")});
            if (!walk_tree(volume, save.path, 1, out.entries, sink, error)) return false;
        }
        for (size_t n = 0; n < found.size(); ++n) {
            if (found[n]) continue;
            error = "there is no save " + request.save_ids[n] + " for " + request.title_id;
            return false;
        }
    }
    if (!request.saves) out.title_name = read_meta(volume, "UDATA/" + request.title_id + "/TitleMeta.xbx", "TitleName");
    if (request.title_data) {
        fatx::entry data;
        const std::string data_dir = "TDATA/" + request.title_id;
        if (volume.stat(data_dir, data) && data.directory()) {
            set_entry top;
            top.directory = true;
            top.attributes = data.attributes;
            top.stamps = data.stamps;
            top.path = "TDATA/" + data.name;
            out.entries.push_back(top);
            if (!walk_tree(volume, top.path, 1, out.entries, sink, error)) return false;
        } else if (!request.saves) {
            error = "there is no title data for " + request.title_id;
            return false;
        } else
            out.title_data = false;
    }
    if (request.saves && out.saves.empty()) {
        error = "there are no saves for " + request.title_id;
        return false;
    }
    return true;
}

namespace {

struct PLAN_PATH {
    bool udata{};
    std::string save;
    std::vector<std::string> names;
};

bool plan_path(const save_set &set, const set_entry &e, PLAN_PATH &out, std::string &error) {
    std::vector<std::string> names;
    if (!fatx::split_path(e.path, names) || names.size() < 2 || names.size() > max_depth + 2) {
        error = "\"" + e.path + "\" is not a path an Xbox save can have";
        return false;
    }
    const bool udata = fatx::same_name(names[0], "UDATA");
    if ((!udata && !fatx::same_name(names[0], "TDATA")) || !fatx::same_name(names[1], set.title_id)) {
        error = "\"" + e.path + "\" is not in " + set.title_id + "'s folders";
        return false;
    }
    out.udata = udata;
    out.names = std::move(names);
    out.save.clear();
    if (udata && (out.names.size() > 3 || (out.names.size() == 3 && e.directory))) out.save = out.names[2];
    return true;
}

} // namespace

bool existing_saves_of(fatx::volume &volume, const save_set &set, std::vector<std::string> &out, std::string &error) {
    out.clear();
    std::set<std::string> seen;
    for (const set_entry &e : set.entries) {
        PLAN_PATH plan;
        if (!plan_path(set, e, plan, error)) return false;
        if (plan.save.empty() || !seen.insert(upper(plan.save)).second) continue;
        fatx::entry there;
        if (volume.stat("UDATA/" + set.title_id + "/" + plan.save, there)) out.push_back(plan.save);
    }
    return true;
}

bool apply(fatx::volume &volume, const save_set &set, const file_source &source, existing_saves mode, u32 now,
           apply_result &result, std::string &error, const file_filter &filter) {
    result = {};
    if (!volume.writable()) {
        error = "the disk is read-only";
        return false;
    }
    if (!title_id_name(set.title_id)) {
        error = "the saves name no title";
        return false;
    }
    std::vector<PLAN_PATH> plans(set.entries.size());
    std::vector<std::string> saves;
    for (size_t n = 0; n < set.entries.size(); ++n) {
        if (!plan_path(set, set.entries[n], plans[n], error)) return false;
        const std::string &save = plans[n].save;
        if (!save.empty() && std::none_of(saves.begin(), saves.end(), [&](const std::string &s) { return fatx::same_name(s, save); }))
            saves.push_back(save);
    }
    if (!existing_saves_of(volume, set, result.existing, error)) return false;
    if (!result.existing.empty() && mode == ES_refuse) {
        error = "the disk has " + std::to_string(result.existing.size()) + " of these saves already";
        return false;
    }
    std::map<std::string, std::string> target;
    for (const std::string &save : saves) {
        const bool there = std::any_of(result.existing.begin(), result.existing.end(),
                                       [&](const std::string &s) { return fatx::same_name(s, save); });
        std::string name = save;
        if (there && mode == ES_keep_both) {
            for (u32 attempt = 0;; ++attempt) {
                const std::string seed = set.content_id() + save + std::to_string(attempt);
                name = upper(sha256_hex({reinterpret_cast<const u8 *>(seed.data()), seed.size()}).substr(0, 12));
                fatx::entry taken;
                if (!volume.stat("UDATA/" + set.title_id + "/" + name, taken)) break;
                if (attempt > 64) {
                    error = "no new save id could be found";
                    return false;
                }
            }
        }
        target[upper(save)] = name;
    }
    const fatx::times fresh{now, now, now};
    fatx::times title_times = fresh;
    for (size_t n = 0; n < set.entries.size(); ++n)
        if (plans[n].udata && plans[n].names.size() == 2 && set.entries[n].directory) title_times = set.entries[n].stamps;
    bool has_udata = false;
    for (const PLAN_PATH &plan : plans) has_udata |= plan.udata;
    if (has_udata && (!volume.make_directory("UDATA", fresh) || !volume.make_directory("UDATA/" + set.title_id, title_times))) {
        error = volume.error();
        return false;
    }
    if (mode == ES_replace)
        for (const std::string &save : result.existing)
            if (!volume.remove_tree("UDATA/" + set.title_id + "/" + save)) {
                error = save + " could not be replaced: " + volume.error();
                return false;
            }
    std::vector<size_t> order(set.entries.size());
    for (size_t n = 0; n < order.size(); ++n) order[n] = n;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (set.entries[a].directory != set.entries[b].directory) return set.entries[a].directory;
        return set.entries[a].directory && plans[a].names.size() < plans[b].names.size();
    });
    for (const size_t n : order) {
        const set_entry &e = set.entries[n];
        PLAN_PATH &plan = plans[n];
        if (!plan.save.empty()) plan.names[2] = target[upper(plan.save)];
        plan.names[1] = set.title_id;
        if (plan.udata && plan.names.size() == 2) continue;
        if (!plan.udata && !set.title_data) continue;
        std::string path;
        for (const std::string &name : plan.names) path += (path.empty() ? "" : "/") + name;
        if (e.directory) {
            if (!plan.udata && plan.names.size() == 2 && !volume.make_directory("TDATA", fresh)) {
                error = volume.error();
                return false;
            }
            fatx::entry there;
            if (volume.stat(path, there)) continue;
            if (!volume.make_directory(path, e.stamps)) {
                error = path + ": " + volume.error();
                return false;
            }
            continue;
        }
        fatx::entry there;
        if (plan.udata && plan.save.empty() && volume.stat(path, there)) continue;
        std::vector<u8> bytes;
        if (!source(e, bytes, error)) {
            if (error.empty()) error = e.path + " could not be read";
            return false;
        }
        if (bytes.size() != e.size || (!e.sha256.empty() && sha256_hex(bytes) != e.sha256)) {
            error = e.path + " is not the file the manifest describes";
            return false;
        }
        if (filter && !filter(e, bytes, error)) {
            if (error.empty()) error = e.path + " could not be written";
            return false;
        }
        const size_t slash = path.rfind('/');
        if (!volume.make_directories(path.substr(0, slash), fresh) ||
            !volume.write_file(path, bytes, e.stamps, static_cast<u8>(e.attributes & ~fatx::A_directory))) {
            error = path + ": " + volume.error();
            return false;
        }
    }
    for (const std::string &save : saves) result.saves_written.push_back(target[upper(save)]);
    if (!volume.flush()) {
        error = volume.error();
        return false;
    }
    result.check = volume.check();
    return true;
}

bool dashboard_file(std::string_view path) {
    const size_t slash = path.rfind('/');
    const std::string_view leaf = slash == std::string_view::npos ? path : path.substr(slash + 1);
    for (const char *name : {"TitleMeta.xbx", "TitleImage.xbx", "SaveMeta.xbx", "SaveImage.xbx"})
        if (fatx::same_name(leaf, name)) return true;
    return false;
}

void record_signatures(save_set &set, const set_entry &entry, std::span<const u8> bytes, const signing_keys &keys) {
    if (!keys.title) return;
    set.signatures_title = true;
    set.signatures_console = keys.console;
    if (entry.directory || dashboard_file(entry.path)) return;
    for (const file_signature &found : find_signatures(bytes, keys.title_key, keys.console ? &keys.hdd_key : nullptr))
        set.signatures.push_back({entry.path, found});
}

std::vector<std::string> unsigned_files(const save_set &set) {
    std::vector<std::string> out;
    for (const set_entry &e : set.entries) {
        if (e.directory || dashboard_file(e.path)) continue;
        if (std::none_of(set.signatures.begin(), set.signatures.end(),
                         [&](const set_signature &s) { return s.path == e.path; }))
            out.push_back(e.path);
    }
    return out;
}

std::vector<std::string> unsigned_files(const save_set &set, const file_source &source) {
    std::vector<std::string> out = unsigned_files(set);
    if (out.empty() || !source) return out;
    struct LISTED {
        std::string path;
        signature digest;
    };
    std::set<std::string> hashed;
    std::vector<LISTED> listed;
    std::vector<u8> bytes;
    std::string why;
    for (const set_entry &e : set.entries) {
        if (std::find(out.begin(), out.end(), e.path) == out.end() || !source(e, bytes, why)) continue;
        if (hashes_itself(bytes))
            hashed.insert(e.path);
        else
            listed.push_back({e.path, sha1::hash(bytes)});
    }
    for (const set_entry &e : set.entries) {
        if (listed.empty()) break;
        if (e.directory || dashboard_file(e.path) || !source(e, bytes, why)) continue;
        std::erase_if(listed, [&](const LISTED &l) {
            if (l.path == e.path ||
                std::search(bytes.begin(), bytes.end(), l.digest.begin(), l.digest.end()) == bytes.end())
                return false;
            hashed.insert(l.path);
            return true;
        });
    }
    std::erase_if(out, [&](const std::string &path) { return hashed.contains(path); });
    return out;
}

bool console_signed(const save_set &set) {
    return std::any_of(set.signatures.begin(), set.signatures.end(),
                       [](const set_signature &s) { return s.where.kind == SK_console; });
}

file_filter resign_filter(const save_set &set, const signing_keys &keys, u32 &signed_files) {
    return [&set, keys, &signed_files](const set_entry &entry, std::vector<u8> &bytes, std::string &error) {
        std::vector<file_signature> mine;
        bool console = false;
        for (const set_signature &s : set.signatures) {
            if (s.path != entry.path) continue;
            mine.push_back(s.where);
            console |= s.where.kind == SK_console;
        }
        if (!console) return true;
        if (!keys.title || !keys.console || !sign_again(bytes, mine, keys.title_key, keys.hdd_key)) {
            error = entry.path + ": its signatures could not be written again";
            return false;
        }
        ++signed_files;
        return true;
    };
}

bool sets_from_files(const std::vector<loose_file> &files, const file_source &source, u32 now,
                     std::vector<save_set> &out, std::string &error) {
    out.clear();
    std::map<std::string, save_set> sets;
    std::map<std::string, std::set<std::string>> known;
    for (const loose_file &file : files) {
        std::vector<std::string> names = split(file.path);
        if (names.empty()) continue;
        const std::string &leaf = names.back();
        if (fatx::same_name(names[0], "__MACOSX") || leaf.rfind("._", 0) == 0 || leaf == ".DS_Store" ||
            fatx::same_name(leaf, "Thumbs.db") || leaf == manifest_name)
            continue;
        size_t start = names.size();
        bool udata = true;
        for (size_t n = 0; n + 1 < names.size(); ++n) {
            if ((fatx::same_name(names[n], "UDATA") || fatx::same_name(names[n], "TDATA")) && title_id_name(names[n + 1])) {
                start = n;
                udata = fatx::same_name(names[n], "UDATA");
                break;
            }
        }
        std::vector<std::string> path;
        if (start < names.size()) {
            path.assign(names.begin() + static_cast<std::ptrdiff_t>(start), names.end());
            path[0] = udata ? "UDATA" : "TDATA";
        } else {
            for (size_t n = 0; n < names.size(); ++n) {
                if (!title_id_name(names[n])) continue;
                path.push_back("UDATA");
                path.insert(path.end(), names.begin() + static_cast<std::ptrdiff_t>(n), names.end());
                break;
            }
        }
        if (path.size() < 2 || (path.size() == 2 && !file.directory)) continue;
        bool valid = path.size() <= max_depth + 2;
        for (const std::string &name : path) valid &= fatx::valid_name(name);
        if (!valid || file.size > 0xFFFFFFFFull) continue;
        const std::string title = upper(path[1]);
        save_set &set = sets[title];
        if (set.title_id.empty()) set.title_id = path[1];
        std::set<std::string> &paths = known[title];
        const u32 stamp = file.written ? file.written : now;
        for (size_t depth = 2; depth <= path.size(); ++depth) {
            const bool directory = depth < path.size() || file.directory;
            const std::string joined = join(path, 0, depth);
            if (!paths.insert(upper(joined)).second) continue;
            set_entry e;
            e.directory = directory;
            e.stamps = {stamp, stamp, stamp};
            e.path = joined;
            if (!directory) {
                e.size = static_cast<u32>(file.size);
                e.origin = file.path;
            }
            if (path[0] == "TDATA") set.title_data = true;
            set.entries.push_back(std::move(e));
        }
    }
    for (auto &[title, set] : sets) {
        for (const set_entry &e : set.entries) {
            const std::vector<std::string> names = split(e.path);
            if (names[0] != "UDATA") continue;
            if (names.size() == 3 && e.directory) set.saves.push_back({names[2], {}});
            const bool title_meta = names.size() == 3 && fatx::same_name(names[2], "TitleMeta.xbx");
            const bool save_meta = names.size() == 4 && fatx::same_name(names[3], "SaveMeta.xbx");
            if (e.directory || (!title_meta && !save_meta) || e.size > 65536) continue;
            std::vector<u8> bytes;
            std::string why;
            if (!source(e, bytes, why)) continue;
            if (title_meta) set.title_name = meta_value(bytes, "TitleName");
            for (set_save &s : set.saves)
                if (save_meta && fatx::same_name(s.id, names[2])) s.name = meta_value(bytes, "Name");
        }
        if (set.saves.empty() && !set.title_data) continue;
        out.push_back(std::move(set));
    }
    if (out.empty()) {
        error = "there are no Xbox saves in it (UDATA\\<title id>\\<save id>\\)";
        return false;
    }
    return true;
}

} // namespace xbox_saves
