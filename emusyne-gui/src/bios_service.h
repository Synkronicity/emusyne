#pragma once
#include <map>
#include <string>
#include <vector>
#include <atomic>
#include <thread>
#include <mutex>
#include <cstdint>
#include "helpers/buf.h"
#include "helpers/hardware_catalog.h"
#include "helpers/hardware_configuration.h"
#include "helpers/sram.h"

class AppSettings;

enum class bios_status {
    unchecked,
    missing,
    bad_hash,
    unknown_hash,
    ok,
};

struct BIOSCheckResult {
    const firmware_file_description *file;
    bios_status status;
    std::string sha256_actual;
    std::string found;
    bool own_location{};
    bool own_location_missing{};
};

struct firmware_file_location {
    std::string path;
    std::string member;
    bool operator==(const firmware_file_location &) const = default;
};

struct bios_sources {
    std::string dir;
    std::map<std::string, firmware_file_location> files;
    bool operator==(const bios_sources &) const = default;
};

std::string bios_default_dir(const char *slug);
std::string bios_get_dir(jsm::systems sys, const AppSettings &s);
void bios_set_dir(jsm::systems sys, const char *dir, AppSettings &s);
bios_sources bios_get_sources(jsm::systems sys, const AppSettings &s);
firmware_file_location bios_file_location(const firmware_file_description &file, const std::string &picked);
// The system's firmware files one file holds, by catalog file name: a zip's members by their hashes (or names), a
// loose file by its hash, else the system's only firmware file.
std::vector<std::pair<std::string, firmware_file_location>> bios_files_in(jsm::systems sys, const std::string &path);

std::vector<BIOSCheckResult> bios_check(jsm::systems sys, const bios_sources &sources,
    const resolved_machine_configuration *configuration = nullptr);

bool bios_ok_to_launch(jsm::systems sys, const bios_sources &sources,
    const resolved_machine_configuration *configuration = nullptr);

bool bios_load(jsm::systems sys, const bios_sources &sources, multi_file_set &mfs,
    std::vector<std::string> &working_paths_out, const resolved_machine_configuration *configuration = nullptr);

struct BiosScanMatch {
    jsm::systems sys;
    std::string directory_id;
    std::string filename;
    std::string label;
    std::string path;
    std::string member;
};

class BiosScan {
public:
    ~BiosScan();
    void start(const std::string &root);
    [[nodiscard]] bool active() const { return running.load(); }
    [[nodiscard]] f32 progress() const;
    [[nodiscard]] std::string current_file();
    [[nodiscard]] bool results_ready() const { return finished.load() && !taken; }
    std::vector<BiosScanMatch> take_results();

private:
    void run(std::string root);
    std::thread th;
    std::atomic<bool> running{false}, finished{false}, cancel{false};
    std::atomic<size_t> hashed{0}, total{0};
    std::mutex mtx;
    std::string cur;
    std::vector<BiosScanMatch> matches;
    bool taken{false};
};

i32 bios_scan_apply(const std::vector<BiosScanMatch> &matches, AppSettings &s);

bool bios_download_available(jsm::systems sys);
std::string bios_download_attribution(jsm::systems sys);

enum class bios_dl_phase { idle, downloading, verifying, installing, done, error };

class BiosDownload {
public:
    ~BiosDownload();
    void start(jsm::systems sys, const std::string &dest_dir);
    void cancel();
    void reset();

    [[nodiscard]] bool active() const { return running.load(); }
    [[nodiscard]] bool finished() const { return done_flag.load(); }
    [[nodiscard]] bool succeeded() const { return ok.load(); }
    [[nodiscard]] f32 progress() const;
    [[nodiscard]] std::string status_text();
    [[nodiscard]] std::string error_text();

private:
    void run(jsm::systems sys, std::string dest_dir);
    std::thread th;
    std::atomic<bool> running{false}, done_flag{false}, ok{false}, cancel_flag{false};
    std::atomic<uint64_t> bytes_done{0}, bytes_total{0};
    std::atomic<i32> phase_v{0};
    std::mutex mtx;
    std::string err;
};
