#pragma once
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/int.h"

#include "fatx.h"
#include "xbox_save_signing.h"
#include "xpr_icon.h"

// An Xbox's game saves and its titles' data on the hard disk's E: (or a memory unit). A title's saves sit
// in UDATA\<title id>\ (eight hex digits): TitleMeta.xbx ("TitleName=" in UTF-16LE), TitleImage.xbx and
// SaveImage.xbx (its icons, XPR textures), and one folder per save, <save id>\ (twelve hex digits),
// holding SaveMeta.xbx ("Name="), its own SaveImage.xbx and the game's files. TDATA\<title id>\ holds
// what the title keeps for itself (caches, settings), apart from its saves. A file signed for its console
// (xbox_save_signing.h) is called damaged on another console until it is signed again with that one's key.
namespace xbox_saves {

// A metadata file: UTF-16LE "Key=Value" lines.
[[nodiscard]] std::string meta_value(std::span<const u8> text, std::string_view key);

[[nodiscard]] std::string sha256_hex(std::span<const u8> bytes);

struct save_info {
    std::string id;
    std::string name;
    fatx::times stamps;
    u32 newest{};
    u64 bytes{};
    u32 files{};
    icon image;
};

struct title_info {
    std::string id;
    std::string name;
    std::vector<save_info> saves;
    bool title_data{};
    u64 title_data_bytes{};
    icon image;
};

[[nodiscard]] bool list_titles(fatx::volume &volume, std::vector<title_info> &out, std::string &error,
                               bool icons = false);

struct set_entry {
    bool directory{};
    u8 attributes{};
    fatx::times stamps;
    u32 size{};
    std::string sha256;
    std::string path;
    std::string origin;
};

struct set_save {
    std::string id;
    std::string name;
};

struct set_signature {
    std::string path;
    file_signature where;
};

struct save_set {
    std::string title_id;
    std::string title_name;
    std::vector<set_save> saves;
    bool title_data{};
    std::string console;
    std::string source;
    i64 captured{};
    std::string reason;
    std::vector<set_entry> entries;
    bool signatures_title{};
    bool signatures_console{};
    std::vector<set_signature> signatures;

    [[nodiscard]] std::string content_id() const;
    [[nodiscard]] u32 newest() const;
    [[nodiscard]] std::string text() const;
    [[nodiscard]] static bool parse(std::string_view text, save_set &out, std::string &error);
};

constexpr const char *manifest_name = "emusyne-save.txt";

struct gather_request {
    std::string title_id;
    std::vector<std::string> save_ids;
    bool saves{true};
    bool title_data{};
};

using file_sink = std::function<bool(const set_entry &entry, std::span<const u8> bytes)>;

[[nodiscard]] bool gather(fatx::volume &volume, const gather_request &request, save_set &out, const file_sink &sink,
                          std::string &error);

using file_source = std::function<bool(const set_entry &entry, std::vector<u8> &bytes, std::string &error)>;
using file_filter = std::function<bool(const set_entry &entry, std::vector<u8> &bytes, std::string &error)>;

enum existing_saves {
    ES_refuse,
    ES_replace,
    ES_keep_both,
};

struct apply_result {
    std::vector<std::string> saves_written;
    std::vector<std::string> existing;
    fatx::check_report check;
};

[[nodiscard]] bool existing_saves_of(fatx::volume &volume, const save_set &set, std::vector<std::string> &out,
                                     std::string &error);

[[nodiscard]] bool apply(fatx::volume &volume, const save_set &set, const file_source &source, existing_saves mode,
                         u32 now, apply_result &result, std::string &error, const file_filter &filter = {});

struct signing_keys {
    bool title{};
    key16 title_key{};
    bool console{};
    key16 hdd_key{};
};
// The dashboard's TitleMeta.xbx, TitleImage.xbx, SaveMeta.xbx and SaveImage.xbx hold no signature.
[[nodiscard]] bool dashboard_file(std::string_view path);
void record_signatures(save_set &set, const set_entry &entry, std::span<const u8> bytes, const signing_keys &keys);
[[nodiscard]] std::vector<std::string> unsigned_files(const save_set &set);
[[nodiscard]] std::vector<std::string> unsigned_files(const save_set &set, const file_source &source);
[[nodiscard]] bool console_signed(const save_set &set);
[[nodiscard]] file_filter resign_filter(const save_set &set, const signing_keys &keys, u32 &signed_files);

struct loose_file {
    std::string path;
    bool directory{};
    u64 size{};
    u32 written{};
};

[[nodiscard]] bool sets_from_files(const std::vector<loose_file> &files, const file_source &source, u32 now,
                                   std::vector<save_set> &out, std::string &error);

} // namespace xbox_saves
