#include <array>
#include <filesystem>
#include <fstream>
#include <string_view>

#include "disc_image.h"
#include "emusyne_build_config.h"
#include "helpers/machine_nvram.h"
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_eeprom.h"
#include "system/xbox/xbox_titles.h"
#include "xiso_loader.h"
#endif

#include "xbox_save_files.h"

namespace xbox_save_files {

namespace {

std::filesystem::path native_path(const std::string &path) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(path.data()), path.size()));
}

std::string utf8_path(const std::filesystem::path &path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}

// The EEPROM is the first 256 bytes of the NVRAM file's record.
bool eeprom_of_nvram(const std::string &nvram_path, std::array<u8, 256> &eeprom) {
    std::ifstream in(native_path(nvram_path), std::ios::binary);
    std::array<u8, machine_nvram::file_bytes> record{};
    if (!in || !in.read(reinterpret_cast<char *>(record.data()), static_cast<std::streamsize>(record.size())))
        return false;
    if (machine_nvram::stored(record.data()) < 256) return false;
    std::copy_n(machine_nvram::bytes(record.data()), eeprom.size(), eeprom.begin());
    return true;
}

bool eeprom_of_disk(const std::string &disk_path, std::array<u8, 256> &eeprom) {
    return eeprom_of_nvram(disk_path + ".nvram", eeprom);
}

bool hdd_key_of([[maybe_unused]] const std::array<u8, 256> &eeprom, [[maybe_unused]] std::array<u8, 16> &key) {
#if EMUSYNE_HAS_CORE(xbox)
    return XBOX::eeprom_hdd_key(eeprom, key);
#else
    return false;
#endif
}

std::string console_text(const std::array<u8, 256> &eeprom) {
    std::string serial;
    for (u32 n = 0; n < 12; ++n) {
        const char c = static_cast<char>(eeprom[0x34 + n]);
        serial += (c >= 0x21 && c <= 0x7E) ? c : '?';
    }
    std::array<u8, 16> key{};
    std::string print;
    if (hdd_key_of(eeprom, key)) {
        std::array<u8, 32> salted{};
        const char tag[] = "xbox hdd key";
        std::copy_n(tag, 12, salted.begin());
        std::copy(key.begin(), key.end(), salted.begin() + 12);
        print = xbox_saves::sha256_hex({salted.data(), 28}).substr(0, 8);
    } else
        print = "s" + xbox_saves::sha256_hex({eeprom.data(), 0x30}).substr(0, 7);
    return serial + " " + print;
}

std::string trimmed(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1);
    return std::string(text);
}

void put_utf8(std::string &out, u32 c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | c >> 6);
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | c >> 12);
        out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | c >> 18);
        out += static_cast<char>(0x80 | (c >> 12 & 0x3F));
        out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

// TOML: a literal string is '...' as written; a basic string is "..." with backslash escapes.
bool toml_string(std::string_view text, std::string &out) {
    out.clear();
    if (text.starts_with("'''") || text.starts_with("\"\"\"")) return false;
    if (text.starts_with('\'')) {
        const size_t end = text.find('\'', 1);
        if (end == std::string_view::npos) return false;
        out = std::string(text.substr(1, end - 1));
        return true;
    }
    if (!text.starts_with('"')) return false;
    for (size_t n = 1; n < text.size(); ++n) {
        const char c = text[n];
        if (c == '"') return true;
        if (c != '\\') {
            out += c;
            continue;
        }
        if (++n >= text.size()) return false;
        switch (text[n]) {
        case 'b': out += '\b'; break;
        case 't': out += '\t'; break;
        case 'n': out += '\n'; break;
        case 'f': out += '\f'; break;
        case 'r': out += '\r'; break;
        case 'e': out += '\x1B'; break;
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case 'u': case 'U': {
            const size_t digits = text[n] == 'u' ? 4 : 8;
            if (n + digits >= text.size()) return false;
            u32 code = 0;
            for (size_t d = 1; d <= digits; ++d) {
                const char h = text[n + d];
                u32 v;
                if (h >= '0' && h <= '9') v = static_cast<u32>(h - '0');
                else if (h >= 'a' && h <= 'f') v = static_cast<u32>(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') v = static_cast<u32>(h - 'A' + 10);
                else return false;
                code = code << 4 | v;
            }
            if (code > 0x10FFFF) return false;
            put_utf8(out, code);
            n += digits;
            break;
        }
        default: return false;
        }
    }
    return false;
}

// A TOML key's dotted parts may be quoted and spaced: [ sys . "files" ] is sys.files.
std::string toml_key(std::string_view text) {
    std::string out;
    for (size_t at = 0; at <= text.size();) {
        size_t dot = text.find('.', at);
        if (dot == std::string_view::npos) dot = text.size();
        std::string part = trimmed(text.substr(at, dot - at));
        if (part.size() >= 2 && (part.front() == '"' || part.front() == '\'') && part.back() == part.front())
            part = part.substr(1, part.size() - 2);
        if (!out.empty()) out += '.';
        out += part;
        at = dot + 1;
    }
    return out;
}

// A TOML array may run over several lines.
i32 open_brackets(std::string_view text) {
    i32 depth = 0;
    char quote = 0;
    for (size_t n = 0; n < text.size(); ++n) {
        const char c = text[n];
        if (quote) {
            if (c == '\\' && quote == '"') ++n;
            else if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '#') {
            break;
        } else if (c == '[') {
            ++depth;
        } else if (c == ']') {
            --depth;
        }
    }
    return depth;
}

struct XEMU_FILES {
    std::string eeprom;
    std::string hdd;
};

bool xemu_files(const std::filesystem::path &settings, XEMU_FILES &out) {
    std::error_code fs_error;
    if (!std::filesystem::is_regular_file(settings, fs_error) ||
        std::filesystem::file_size(settings, fs_error) > (static_cast<u64>(1) << 20) || fs_error)
        return false;
    std::ifstream in(settings, std::ios::binary);
    if (!in) return false;
    out = {};
    std::string table;
    i32 array_depth = 0;
    for (std::string line; std::getline(in, line);) {
        const std::string text = trimmed(line);
        if (array_depth > 0) {
            array_depth += open_brackets(text);
            continue;
        }
        if (text.empty() || text.front() == '#') continue;
        if (text.starts_with("[[")) {
            table = "[[";
            continue;
        }
        if (text.front() == '[') {
            const size_t end = text.find(']');
            table = end == std::string::npos ? "[[" : toml_key(std::string_view(text).substr(1, end - 1));
            continue;
        }
        const size_t equals = text.find('=');
        if (equals == std::string::npos) continue;
        const std::string key = toml_key(std::string_view(text).substr(0, equals));
        const std::string full = table.empty() ? key : table + "." + key;
        const std::string value = trimmed(std::string_view(text).substr(equals + 1));
        array_depth = std::max(0, open_brackets(value));
        if (full == "sys.files.eeprom_path") static_cast<void>(toml_string(value, out.eeprom));
        else if (full == "sys.files.hdd_path") static_cast<void>(toml_string(value, out.hdd));
    }
    return true;
}

std::string in_folder(const std::filesystem::path &folder, const std::string &path) {
    const std::filesystem::path named = native_path(path);
    return utf8_path(named.is_relative() ? folder / named : named);
}

std::function<bool(const std::string &, xbox_saves::key16 &, std::string &)> title_keys(std::vector<std::string> places) {
    return [places = std::move(places)](const std::string &title_id, xbox_saves::key16 &key, std::string &disc) {
        return find_title_key(places, title_id, key, disc);
    };
}

bool parse_title_id(const std::string &text, u32 &out) {
    if (text.size() != 8) return false;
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

} // namespace

// The EEPROM is 256 bytes. Its serial number is twelve characters at 34h;
// the HDD key comes out of the protected section.
std::string console_of_disk(const std::string &disk_path) {
    std::array<u8, 256> eeprom{};
    if (!eeprom_of_disk(disk_path, eeprom)) return {};
    return console_text(eeprom);
}

std::string console_of(const console_eeprom &eeprom) {
    return eeprom.where == EW_none ? std::string() : console_text(eeprom.bytes);
}

bool read_eeprom(const std::string &path, console_eeprom &out, std::string &error) {
    std::error_code fs_error;
    const std::filesystem::path file = native_path(path);
    const u64 size = std::filesystem::is_regular_file(file, fs_error) ? std::filesystem::file_size(file, fs_error) : 0;
    if (fs_error || !size) {
        error = "it cannot be read";
        return false;
    }
    std::array<u8, 256> eeprom{};
    if (size == machine_nvram::file_bytes) {
        if (!eeprom_of_nvram(path, eeprom)) {
            error = "it is an NVRAM file that holds no EEPROM";
            return false;
        }
    } else if (size == eeprom.size()) {
        std::ifstream in(file, std::ios::binary);
        if (!in || !in.read(reinterpret_cast<char *>(eeprom.data()), static_cast<std::streamsize>(eeprom.size()))) {
            error = "it cannot be read";
            return false;
        }
    } else {
        error = "it is not an Xbox EEPROM (256 bytes, or an Emusyne NVRAM file of 528)";
        return false;
    }
    std::array<u8, 16> key{};
    if (!hdd_key_of(eeprom, key)) {
        error = "its HDD key does not open with any retail Xbox's EEPROM key (1.0, 1.1 to 1.5, or 1.6)";
        return false;
    }
    out.path = path;
    out.bytes = eeprom;
    return true;
}

console_eeprom find_eeprom(const std::string &disk_path, const std::vector<std::string> &xemu_folders) {
    console_eeprom out;
    std::string error;
    if (read_eeprom(disk_path + ".nvram", out, error)) {
        out.where = EW_nvram;
        return out;
    }
    const std::filesystem::path folder = native_path(disk_path).parent_path();
    if (read_eeprom(utf8_path(folder / "eeprom.bin"), out, error)) {
        out.where = EW_beside_disk;
        return out;
    }
    std::vector<std::filesystem::path> places{folder};
    for (const std::string &place : xemu_folders)
        if (!place.empty()) places.push_back(native_path(place));
    for (const std::filesystem::path &place : places) {
        XEMU_FILES files;
        if (!xemu_files(place / "xemu.toml", files)) continue;
        const std::string eeprom = files.eeprom.empty() ? utf8_path(place / "eeprom.bin") : in_folder(place, files.eeprom);
        if (!files.hdd.empty() && !same_file(in_folder(place, files.hdd), disk_path)) {
            if (out.xemu_other_disk.empty()) out.xemu_other_disk = eeprom;
            continue;
        }
        if (read_eeprom(eeprom, out, error)) {
            out.where = EW_xemu_settings;
            out.xemu_other_disk.clear();
            return out;
        }
    }
    out.where = EW_none;
    out.path.clear();
    out.bytes = {};
    return out;
}

bool find_title_key([[maybe_unused]] const std::vector<std::string> &places,
                    [[maybe_unused]] const std::string &title_id, [[maybe_unused]] xbox_saves::key16 &key,
                    [[maybe_unused]] std::string &disc) {
#if EMUSYNE_HAS_CORE(xbox)
    u32 wanted = 0;
    if (!parse_title_id(title_id, wanted)) return false;
    std::vector<std::string> discs;
    for (const std::string &place : places) {
        if (place.empty()) continue;
        std::error_code fs_error;
        const std::filesystem::path path = native_path(place);
        if (!std::filesystem::is_directory(path, fs_error)) {
            discs.push_back(place);
            continue;
        }
        for (std::filesystem::directory_iterator it(path, fs_error), end; !fs_error && it != end;
             it.increment(fs_error)) {
            std::string extension = utf8_path(it->path().extension());
            for (char &c : extension) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
            const std::string name = utf8_path(it->path());
            // A split CCI's later parts (NAME.2.cci, ...) are read with its first.
            const bool later_part = extension == ".cci" && name.size() > 6 && name[name.size() - 6] == '.' &&
                                    name[name.size() - 5] >= '2' && name[name.size() - 5] <= '9';
            if ((extension == ".iso" || extension == ".xiso" || ((extension == ".cci" || extension == ".cso" ||
                 extension == ".zso") && !later_part)) && it->is_regular_file(fs_error))
                discs.push_back(name);
        }
    }
    for (u32 pass = 0; pass < 2; ++pass) {
        for (const std::string &path : discs) {
            u64 offset = 0, length = 0;
            const std::string native = utf8_path(native_path(path));
            if (!xiso_game_partition(native.c_str(), offset, length)) continue;
            std::string open_error;
            const std::unique_ptr<disc_image> image = open_disc_image(native.c_str(), open_error);
            if (!image) continue;
            const XBOX::title_info title = XBOX::read_disc_title(
                [&](u64 at, void *out, u64 bytes) {
                    if (at > length || bytes > length - at) return false;
                    return image->read(offset + at, out, bytes);
                },
                length);
            if (!title.id) continue;
            if (pass == 0 && title.id == wanted) {
                key = xbox_saves::title_key(title.signature_key);
                disc = path;
                return true;
            }
            for (u32 n = 0; pass == 1 && n < title.alternate_ids.size(); ++n) {
                if (title.alternate_ids[n] != wanted) continue;
                key = xbox_saves::title_key(title.alternate_signature_keys[n]);
                disc = path;
                return true;
            }
        }
    }
#endif
    return false;
}

bool nvram_with_hdd_key(const std::string &nvram_path, const std::string &out_path,
                        [[maybe_unused]] const xbox_saves::key16 &key, std::string &error) {
    std::array<u8, machine_nvram::file_bytes> record{};
    {
        std::ifstream in(native_path(nvram_path), std::ios::binary);
        if (!in || !in.read(reinterpret_cast<char *>(record.data()), static_cast<std::streamsize>(record.size()))) {
            error = nvram_path + " cannot be read";
            return false;
        }
    }
    std::array<u8, 256> eeprom{};
    if (machine_nvram::stored(record.data()) < eeprom.size()) {
        error = nvram_path + " holds no EEPROM";
        return false;
    }
    std::copy_n(machine_nvram::bytes(record.data()), eeprom.size(), eeprom.begin());
#if EMUSYNE_HAS_CORE(xbox)
    const bool sealed = XBOX::set_eeprom_hdd_key(eeprom, key);
#else
    const bool sealed = false;
#endif
    if (!sealed) {
        error = "its EEPROM does not open with any retail Xbox's EEPROM key";
        return false;
    }
    std::copy(eeprom.begin(), eeprom.end(), machine_nvram::bytes(record.data()));
    std::ofstream out(native_path(out_path), std::ios::binary | std::ios::trunc);
    if (!out ||
        !out.write(reinterpret_cast<const char *>(record.data()), static_cast<std::streamsize>(record.size()))) {
        error = out_path + " cannot be written";
        return false;
    }
    return true;
}

signing signing_for_disk(const std::string &disk_path, std::vector<std::string> places) {
    signing out;
    std::array<u8, 256> eeprom{};
    xbox_saves::key16 hdd_key{};
    out.console = eeprom_of_disk(disk_path, eeprom) && hdd_key_of(eeprom, hdd_key);
    if (out.console) out.hdd_key = xbox_saves::console_key(hdd_key, eeprom), out.kernel_hdd_key = hdd_key;
    out.title_key = title_keys(std::move(places));
    return out;
}

signing signing_for(const console_eeprom &eeprom, std::vector<std::string> places) {
    signing out;
    xbox_saves::key16 hdd_key{};
    out.console = eeprom.where != EW_none && hdd_key_of(eeprom.bytes, hdd_key);
    if (out.console) out.hdd_key = xbox_saves::console_key(hdd_key, eeprom.bytes), out.kernel_hdd_key = hdd_key;
    out.no_eeprom = eeprom.where == EW_none;
    out.title_key = title_keys(std::move(places));
    return out;
}

} // namespace xbox_save_files
