#include "benchmark.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "helpers/input_record.h"
#include "miniz.h"
#include "mini/ini.h"
#include "nanosha256.h"

namespace fs = std::filesystem;

static std::string sha256_file_hex(const std::string &path)
{
    FILE *file = fopen(path.c_str(), "rb");
    if (!file) return {};
    SHA256_CTX context;
    SHA256_Init(&context);
    uint8_t buffer[65536];
    size_t size;
    while ((size = fread(buffer, 1, sizeof(buffer), file)) > 0)
        SHA256_Update(&context, buffer, size);
    fclose(file);
    uint8_t digest[32];
    SHA256_Final(digest, &context);
    char hex[65];
    for (i32 i = 0; i < 32; i++)
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    hex[64] = 0;
    return hex;
}

static std::string basename_of(const std::string &path)
{
    size_t separator = path.find_last_of("/\\");
    return separator == std::string::npos
            ? path : path.substr(separator + 1);
}

static std::string stem_of(const std::string &path)
{
    std::string basename = basename_of(path);
    size_t dot = basename.find_last_of('.');
    return dot == std::string::npos
            ? basename : basename.substr(0, dot);
}

static bool iequals(const std::string &left, const std::string &right)
{
    if (left.size() != right.size()) return false;
    for (size_t i = 0; i < left.size(); i++)
        if (tolower(static_cast<u8>(left[i]))
            != tolower(static_cast<u8>(right[i])))
            return false;
    return true;
}

static bool extract_sparse(mz_zip_archive &zip, mz_uint index, const std::string &path)
{
    mz_zip_archive_file_stat stat;
    if (!mz_zip_reader_file_stat(&zip, index, &stat)) return false;
    struct sink {
        std::ofstream file;
        mz_uint64 end = 0;
        bool ok = true;
    } out{std::ofstream(path, std::ios::binary | std::ios::trunc)};
    if (!out.file) return false;
    const auto write = [](void *opaque, mz_uint64 offset, const void *data, size_t size) -> size_t {
        static const u8 zeros[64 * 1024] = {};
        auto &sink = *static_cast<struct sink *>(opaque);
        const auto *bytes = static_cast<const u8 *>(data);
        bool zero = true;
        for (size_t at = 0; zero && at < size; at += sizeof zeros)
            zero = !std::memcmp(bytes + at, zeros, std::min(sizeof zeros, size - at));
        if (!zero) {
            sink.file.seekp(static_cast<std::streamoff>(offset));
            sink.file.write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
            sink.ok = sink.ok && static_cast<bool>(sink.file);
            sink.end = offset + size;
        }
        return size;
    };
    const bool extracted = mz_zip_reader_extract_to_callback(&zip, index, write, &out, 0);
    // Not a resize: libc++'s resize_file truncated the size to 32 bits.
    if (extracted && out.ok && out.end < stat.m_uncomp_size) {
        out.file.seekp(static_cast<std::streamoff>(stat.m_uncomp_size - 1));
        out.file.put(0);
        out.ok = static_cast<bool>(out.file);
    }
    out.file.close();
    return extracted && out.ok;
}

static bool benchmark_ini_matches(const std::string &path, const benchmark_spec &spec)
{
    mINI::INIFile file(path);
    mINI::INIStructure ini;
    if (!file.read(ini) || !ini.has("benchmark")) {
        std::printf("\n[benchmark] cannot read benchmark.ini\n");
        return false;
    }
    auto &benchmark = ini["benchmark"];
    if (!benchmark.has("format") || benchmark.get("format") != "2") {
        std::printf("\n[benchmark] benchmark.ini format 2 is required\n");
        return false;
    }
    if (!benchmark.has("core_mode") || benchmark.get("core_mode") != spec.core_mode_id) {
        std::printf("\n[benchmark] benchmark.ini mode does not match the EINP2 recording\n");
        return false;
    }
    if (!benchmark.has("construction_hash")) {
        std::printf("\n[benchmark] benchmark.ini has no construction hash\n");
        return false;
    }
    try {
        if (std::stoull(benchmark.get("construction_hash"), nullptr, 16) != spec.construction_request.hash) {
            std::printf("\n[benchmark] benchmark.ini construction does not match the EINP2 recording\n");
            return false;
        }
    } catch (...) {
        std::printf("\n[benchmark] benchmark.ini has an invalid construction hash\n");
        return false;
    }
    return true;
}

bool benchmark_create_zip(
        const std::string &einp_path,
        const std::string &zip_path,
        const std::string &media_path)
{
    input_record_header header;
    std::vector<input_record_line> body;
    if (!read_input_record(einp_path, header, body)) {
        std::fprintf(stderr,
                     "[benchmark] cannot read EINP2 recording %s\n",
                     einp_path.c_str());
        return false;
    }
    machine_construction_request request;
    configuration_error error;
    if (!input_record_machine_construction_request(
                header, request, error)) {
        std::fprintf(stderr,
                     "[benchmark] invalid machine construction: %s\n",
                     error.message.c_str());
        return false;
    }
    std::vector<std::pair<std::string_view, i64>> pinned_options;
    for (const auto &recorded : header.options) {
        const core_option_description *option =
                get_hardware_catalog().find_core_option(*request.mode, {recorded.first});
        if (!option || option->kind == COK_action) {
            std::fprintf(stderr, "[benchmark] recording contains unsupported option %s\n",
                         recorded.first.c_str());
            return false;
        }
    }
    for (const core_option_description &option : request.mode->options) {
        if (option.kind == COK_action) continue;
        const auto recorded = std::find_if(header.options.begin(), header.options.end(),
            [&](const auto &entry) { return entry.first == option.id.value; });
        if (!option.record && recorded == header.options.end()) continue;
        pinned_options.emplace_back(option.id.value, recorded != header.options.end()
            ? recorded->second : core_option_unrecorded_value(option));
    }

    std::string name =
            stem_of(header.rom.empty() ? einp_path : header.rom);
    for (const auto &binding : header.resource_bindings)
        if (binding.slot_id == "disc" && !binding.backing_path.empty())
            name = stem_of(binding.backing_path);
    std::string media_name;
    std::string media_sha256;
    uintmax_t media_size = 0;
    if (!media_path.empty()) {
        std::error_code media_error;
        if (!fs::is_regular_file(media_path, media_error)
            || media_error) {
            std::fprintf(stderr,
                         "[benchmark] cannot read embedded media %s\n",
                         media_path.c_str());
            return false;
        }
        media_size = fs::file_size(media_path, media_error);
        media_sha256 = sha256_file_hex(media_path);
        if (media_error || media_sha256.empty()) {
            std::fprintf(stderr,
                         "[benchmark] cannot identify embedded media %s\n",
                         media_path.c_str());
            return false;
        }
        media_name = basename_of(header.rom);
        if (media_name.empty()) media_name = basename_of(media_path);
    }
    std::ostringstream ini;
    ini << "[benchmark]\n"
        << "format=2\n"
        << "core_mode=" << header.core_mode << "\n"
        << "construction_hash=" << std::hex << request.hash << std::dec << "\n"
        << "name=" << name << "\n"
        << "render_off=0\n"
        << "present_skip=" << (header.core_mode.rfind("xbox", 0) == 0 ? 0 : 1) << "\n"
        << "deterministic=0\n\n";
    if (!media_path.empty()) {
        ini << "[media]\n"
            << "file=" << media_name << "\n"
            << "size=" << media_size << "\n"
            << "sha256=" << media_sha256 << "\n\n";
    }
    if (!pinned_options.empty()) {
        ini << "[options." << header.core_mode << "]\n";
        for (const auto &option : pinned_options)
            ini << option.first << "=" << option.second << "\n";
        ini << "\n";
    }

    mz_zip_archive zip{};
    mz_uint writer_flags = media_size >= 0xffffffffULL
            ? MZ_ZIP_FLAG_WRITE_ZIP64 : 0;
    if (!mz_zip_writer_init_file_v2(
                &zip, zip_path.c_str(), 0, writer_flags)) {
        std::fprintf(stderr,
                     "[benchmark] cannot create %s\n",
                     zip_path.c_str());
        return false;
    }
    const std::string ini_text = ini.str();
    const std::string recording_name = basename_of(einp_path);
    const std::string media_entry = "media/" + media_name;
    bool ok =
            mz_zip_writer_add_mem(
                    &zip, "benchmark.ini",
                    ini_text.data(), ini_text.size(),
                    MZ_BEST_COMPRESSION)
            && mz_zip_writer_add_file(
                    &zip, recording_name.c_str(),
                    einp_path.c_str(), nullptr, 0,
                    MZ_BEST_COMPRESSION);
    if (ok && !media_path.empty())
        ok = mz_zip_writer_add_file(
                &zip, media_entry.c_str(),
                media_path.c_str(), nullptr, 0,
                MZ_BEST_SPEED);
    ok = ok
            && mz_zip_writer_finalize_archive(&zip);
    if (!mz_zip_writer_end(&zip)) ok = false;
    if (!ok) {
        std::fprintf(stderr,
                     "[benchmark] failed while writing %s\n",
                     zip_path.c_str());
        return false;
    }

    std::printf("[benchmark] wrote %s (%s, machine %016llx%s)\n",
                zip_path.c_str(), header.core_mode.c_str(),
                static_cast<unsigned long long>(request.hash),
                media_path.empty() ? "" : ", embedded media");
    return true;
}

bool benchmark_embed_media(
        const std::string &source_zip_path,
        const std::string &zip_path,
        const std::string &media_path)
{
    if (source_zip_path == zip_path) {
        std::fprintf(stderr,
                     "[benchmark] embedded bundle needs a new output path\n");
        return false;
    }

    benchmark_spec source;
    if (!benchmark_load_zip(source_zip_path, source))
        return false;
    auto cleanup = [&source]() {
        std::error_code error;
        fs::remove_all(source.tmp_dir, error);
    };
    if (!source.embedded_media_path.empty()) {
        std::fprintf(stderr,
                     "[benchmark] source bundle already has embedded media\n");
        cleanup();
        return false;
    }

    std::error_code media_error;
    uintmax_t media_size = fs::file_size(media_path, media_error);
    std::string media_sha256 = sha256_file_hex(media_path);
    if (media_error || media_sha256.empty()) {
        std::fprintf(stderr,
                     "[benchmark] cannot identify embedded media %s\n",
                     media_path.c_str());
        cleanup();
        return false;
    }

    fs::path ini_path = fs::path(source.tmp_dir) / "benchmark.ini";
    std::ifstream ini_file(ini_path, std::ios::binary);
    std::ostringstream ini_stream;
    ini_stream << ini_file.rdbuf();
    std::string ini_text = ini_stream.str();
    if (!ini_file || ini_text.empty()) {
        std::fprintf(stderr,
                     "[benchmark] cannot read extracted benchmark.ini\n");
        cleanup();
        return false;
    }
    if (ini_text.back() != '\n') ini_text += '\n';
    const std::string media_name = basename_of(source.rom_name);
    ini_text += "\n[media]\nfile=" + media_name
            + "\nsize=" + std::to_string(media_size)
            + "\nsha256=" + media_sha256 + "\n";

    mz_zip_archive reader{};
    mz_zip_archive writer{};
    bool reader_open = mz_zip_reader_init_file(
            &reader, source_zip_path.c_str(), 0);
    mz_uint writer_flags = media_size >= 0xffffffffULL
            ? MZ_ZIP_FLAG_WRITE_ZIP64 : 0;
    bool writer_open = reader_open
            && mz_zip_writer_init_file_v2(
                    &writer, zip_path.c_str(), 0, writer_flags);
    bool ok = reader_open && writer_open
            && mz_zip_writer_add_mem(
                    &writer, "benchmark.ini",
                    ini_text.data(), ini_text.size(),
                    MZ_BEST_COMPRESSION);
    if (ok) {
        mz_uint file_count = mz_zip_reader_get_num_files(&reader);
        for (mz_uint i = 0; i < file_count && ok; i++) {
            mz_zip_archive_file_stat stat;
            if (!mz_zip_reader_file_stat(&reader, i, &stat))
                ok = false;
            else {
                std::string entry = stat.m_filename;
                std::string lower = basename_of(entry);
                std::transform(
                        lower.begin(), lower.end(), lower.begin(),
                        [](u8 value) {
                            return static_cast<char>(tolower(value));
                        });
                if (lower == "benchmark.ini"
                    || entry.rfind("media/", 0) == 0
                    || entry.rfind("media\\", 0) == 0)
                    continue;
                ok = mz_zip_writer_add_from_zip_reader(
                        &writer, &reader, i);
            }
        }
    }
    const std::string media_entry = "media/" + media_name;
    if (ok)
        ok = mz_zip_writer_add_file(
                &writer, media_entry.c_str(),
                media_path.c_str(), nullptr, 0,
                MZ_BEST_SPEED);
    if (ok) ok = mz_zip_writer_finalize_archive(&writer);
    if (writer_open && !mz_zip_writer_end(&writer)) ok = false;
    if (reader_open) mz_zip_reader_end(&reader);
    cleanup();

    if (!ok) {
        std::fprintf(stderr,
                     "[benchmark] failed while writing %s\n",
                     zip_path.c_str());
        return false;
    }
    std::printf(
            "[benchmark] wrote %s with embedded %s (%llu bytes, %s)\n",
            zip_path.c_str(), media_name.c_str(),
            static_cast<unsigned long long>(media_size),
            media_sha256.c_str());
    return true;
}

bool benchmark_load_zip(const std::string &zip_path, benchmark_spec &out)
{
    out = benchmark_spec{};
    out.zip_path = zip_path;
    out.zip_sha256 = sha256_file_hex(zip_path);

    std::error_code error;
    fs::path temporary = fs::temp_directory_path(error)
            / ("emusyne-bench-" + stem_of(zip_path));
    fs::remove_all(temporary, error);
    if (!fs::create_directories(temporary, error) && error) {
        std::printf("\n[benchmark] cannot create temp dir %s\n",
                    temporary.string().c_str());
        return false;
    }
    out.tmp_dir = temporary.string();

    mz_zip_archive zip{};
    if (!mz_zip_reader_init_file(&zip, zip_path.c_str(), 0)) {
        std::printf("\n[benchmark] cannot open zip %s\n",
                    zip_path.c_str());
        return false;
    }
    std::string benchmark_ini_path;
    std::string embedded_media_path;
    mz_uint file_count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < file_count; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat)
            || stat.m_is_directory)
            continue;
        std::string entry = stat.m_filename;
        bool in_nvram = entry.rfind("nvram/", 0) == 0
                || entry.rfind("nvram\\", 0) == 0;
        bool in_media = entry.rfind("media/", 0) == 0
                || entry.rfind("media\\", 0) == 0;
        std::string basename = basename_of(entry);
        fs::path destination =
                in_nvram   ? (temporary / "nvram" / basename)
                : in_media ? (temporary / "media" / basename)
                : (temporary / basename);
        fs::create_directories(destination.parent_path(), error);
        if (in_media ? !extract_sparse(zip, i, destination.string())
                     : !mz_zip_reader_extract_to_file(&zip, i, destination.string().c_str(), 0))
            continue;
        std::string lower = basename;
        std::transform(
                lower.begin(), lower.end(), lower.begin(),
                [](u8 value) {
                    return static_cast<char>(tolower(value));
                });
        if (in_nvram)
            out.nvram_files.push_back(destination.string());
        else if (in_media)
            embedded_media_path = destination.string();
        else if (lower.size() > 5
                 && lower.substr(lower.size() - 5) == ".einp")
            out.einp_path = destination.string();
        else if (lower == "benchmark.ini")
            benchmark_ini_path = destination.string();
    }
    mz_zip_reader_end(&zip);

    if (out.einp_path.empty()) {
        std::printf("\n[benchmark] zip has no .einp recording\n");
        return false;
    }

    input_record_header header;
    std::vector<input_record_line> body;
    if (!read_input_record(out.einp_path, header, body)) {
        std::printf("\n[benchmark] cannot read recording %s\n",
                    out.einp_path.c_str());
        return false;
    }
    configuration_error construction_error;
    if (!input_record_machine_construction_request(
                header, out.construction_request,
                construction_error)) {
        std::printf("\n[benchmark] invalid machine construction: %s\n",
                    construction_error.message.c_str());
        return false;
    }
    out.core_mode_id = header.core_mode;
    out.core_key = header.core_family;
    out.rom_name = header.rom;
    out.system = out.construction_request.mode->system;
    if (out.rom_name.empty()) {
        std::printf("\n[benchmark] recording carries no rom name\n");
        return false;
    }

    if (benchmark_ini_path.empty()) {
        std::printf("\n[benchmark] zip has no benchmark.ini\n");
        return false;
    }
    if (!benchmark_ini_matches(benchmark_ini_path, out)) return false;

    out.name = stem_of(out.rom_name.empty() ? zip_path : out.rom_name);
    {
        mINI::INIFile file(benchmark_ini_path);
        mINI::INIStructure ini;
        if (file.read(ini)) {
            if (ini.has("benchmark")) {
                auto &benchmark = ini["benchmark"];
                if (benchmark.has("name")
                    && !benchmark.get("name").empty())
                    out.name = benchmark.get("name");
                if (benchmark.has("notes"))
                    out.notes = benchmark.get("notes");
                if (benchmark.has("render_off"))
                    out.render_off =
                            benchmark.get("render_off") == "1"
                            || iequals(
                                    benchmark.get("render_off"), "true");
                if (benchmark.has("present_skip"))
                    out.present_skip =
                            benchmark.get("present_skip") == "1"
                            || iequals(
                                    benchmark.get("present_skip"), "true");
                if (benchmark.has("fps_cap")) {
                    try {
                        out.fps_cap =
                                std::stoi(benchmark.get("fps_cap"));
                    } catch (...) {
                    }
                }
                if (benchmark.has("deterministic"))
                    out.deterministic =
                            benchmark.get("deterministic") == "1"
                            || iequals(
                                    benchmark.get("deterministic"), "true");
                if (benchmark.has("pc_cpu_mhz")) {
                    try {
                        out.pc_cpu_mhz =
                                std::stoi(benchmark.get("pc_cpu_mhz"));
                    } catch (...) {
                        out.pc_cpu_mhz = -1;
                    }
                    if (out.pc_cpu_mhz < 1 || out.pc_cpu_mhz > 1000) {
                        std::printf("\n[benchmark] invalid pc_cpu_mhz (expected 1..1000)\n");
                        return false;
                    }
                }
                if (benchmark.has("pc_cpu")) out.pc_cpu = benchmark.get("pc_cpu");
                if (benchmark.has("pc_ram_mb")) {
                    try {
                        out.pc_ram_mb = std::stoi(benchmark.get("pc_ram_mb"));
                    } catch (...) {
                        out.pc_ram_mb = -1;
                    }
                    if (out.pc_ram_mb < 1 || out.pc_ram_mb > 128) {
                        std::printf("\n[benchmark] invalid pc_ram_mb (expected 1..128)\n");
                        return false;
                    }
                }
                if (benchmark.has("tail_hold_frames")) {
                    try {
                        out.tail_hold_frames = std::stoull(benchmark.get("tail_hold_frames"));
                    } catch (...) {
                        std::printf("\n[benchmark] invalid tail_hold_frames\n");
                        return false;
                    }
                }
                if (benchmark.has("switch_at")) {
                    try {
                        out.switch_at = std::stoull(benchmark.get("switch_at"));
                    } catch (...) {
                        std::printf("\n[benchmark] invalid switch_at\n");
                        return false;
                    }
                }
                if (benchmark.has("bench_from")) {
                    try {
                        unsigned long long start = std::stoull(
                                benchmark.get("bench_from"));
                        out.segments.push_back({
                                "window", start, 0,
                        });
                    } catch (...) {
                    }
                }
            }
            if (ini.has("media")) {
                auto &media = ini["media"];
                if (embedded_media_path.empty()
                    || !media.has("file")
                    || !media.has("size")
                    || !media.has("sha256")
                    || basename_of(embedded_media_path)
                            != media.get("file")) {
                    std::printf(
                            "\n[benchmark] embedded media metadata does not match the zip\n");
                    return false;
                }
                try {
                    out.embedded_media_size =
                            std::stoull(media.get("size"));
                } catch (...) {
                    std::printf(
                            "\n[benchmark] embedded media has an invalid size\n");
                    return false;
                }
                std::error_code media_error;
                if (fs::file_size(
                            embedded_media_path, media_error)
                            != out.embedded_media_size
                    || media_error) {
                    std::printf(
                            "\n[benchmark] embedded media size check failed\n");
                    return false;
                }
                out.embedded_media_sha256 =
                        sha256_file_hex(embedded_media_path);
                if (out.embedded_media_sha256
                        != media.get("sha256")) {
                    std::printf(
                            "\n[benchmark] embedded media SHA-256 check failed\n");
                    return false;
                }
                out.embedded_media_path =
                        embedded_media_path;
            } else if (!embedded_media_path.empty()) {
                std::printf(
                        "\n[benchmark] zip has embedded media without metadata\n");
                return false;
            }
            std::string option_section = "options." + out.core_mode_id;
            if (ini.has(option_section)) {
                for (const auto &option : ini[option_section]) {
                    try {
                        std::string key = option.first;
                        i32 value = std::stoi(option.second);
                        core_option_replace_deprecated(key, value, true, "a benchmark bundle");
                        out.options.emplace_back(key, value);
                    } catch (...) {
                    }
                }
            }
            const std::string switch_section = "switch_options." + out.core_mode_id;
            if (ini.has(switch_section)) {
                for (const auto &option : ini[switch_section]) {
                    try {
                        std::string key = option.first;
                        i32 value = std::stoi(option.second);
                        core_option_replace_deprecated(key, value, true, "a benchmark bundle");
                        out.switch_options.emplace_back(key, value);
                    } catch (...) {
                        std::printf("\n[benchmark] invalid %s value for %s\n", switch_section.c_str(),
                                    option.first.c_str());
                        return false;
                    }
                }
            }
            if (out.switch_at && out.switch_options.empty()) {
                std::printf("\n[benchmark] switch_at without a [%s] section\n", switch_section.c_str());
                return false;
            }
            if (ini.has("segments")) {
                for (const auto &segment : ini["segments"]) {
                    const std::string &value = segment.second;
                    size_t colon = value.find(':');
                    try {
                        unsigned long long start =
                                std::stoull(value.substr(0, colon));
                        unsigned long long end =
                                colon == std::string::npos
                                ? 0
                                : std::stoull(value.substr(colon + 1));
                        out.segments.push_back({
                                segment.first, start, end,
                        });
                    } catch (...) {
                    }
                }
            }
        }
    }
    out.valid = true;
    return true;
}
