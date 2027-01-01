#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include "headless.h"
#include "helpers/test_env.h"
#include "audio_cd_folder.h"
#include "disc_image.h"
#include "launch_extension.h"
#include "qcow2_host.h"
#include "folder_disc.h"
#include "xbox360_game_content.h"

#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace headless {

// ---- small helpers ---------------------------------------------------------

// CRC32 (IEEE, poly 0xEDB88320) -- matches Python zlib.crc32 / binascii.crc32. Used as the
// authoritative per-frame hash so the regression runner can compare frames without decoding PNGs.
u32 crc32_buf(const void *data, size_t len)
{
    static u32 table[256];
    static bool init = false;
    if (!init) {
        for (u32 i = 0; i < 256; i++) {
            u32 c = i;
            for (i32 k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    u32 crc = 0xFFFFFFFFu;
    const u8 *p = static_cast<const u8 *>(data);
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

namespace {

u64 frame_dhash(const void *rgba, u32 W, u32 H, u8 &avg_luma_out)
{
    if (!W || !H) { avg_luma_out = 0; return 0; }
    const u8 *p = static_cast<const u8 *>(rgba);
    constexpr u32 GW = 9, GH = 8;
    u32 cell[GH][GW];
    u64 total = 0;
    for (u32 gy = 0; gy < GH; gy++) {
        u32 y0 = gy * H / GH, y1 = (gy + 1) * H / GH; if (y1 <= y0) y1 = y0 + 1;
        for (u32 gx = 0; gx < GW; gx++) {
            u32 x0 = gx * W / GW, x1 = (gx + 1) * W / GW; if (x1 <= x0) x1 = x0 + 1;
            u64 sum = 0; u32 n = 0;
            for (u32 y = y0; y < y1 && y < H; y++) {
                const u8 *row = p + (static_cast<size_t>(y) * W + x0) * 4;
                for (u32 x = x0; x < x1 && x < W; x++, row += 4) {
                    // ITU-R BT.601 luma, integer (R*77 + G*150 + B*29) >> 8
                    sum += (row[0] * 77u + row[1] * 150u + row[2] * 29u) >> 8;
                    n++;
                }
            }
            cell[gy][gx] = n ? static_cast<u32>(sum / n) : 0;
            total += cell[gy][gx];
        }
    }
    u64 hash = 0; i32 bit = 0;
    for (u32 gy = 0; gy < GH; gy++)
        for (u32 gx = 0; gx < GW - 1; gx++, bit++)
            if (cell[gy][gx] > cell[gy][gx + 1]) hash |= (1ull << bit);
    avg_luma_out = static_cast<u8>(total / (GW * GH));
    return hash;
}

void ready_store(persistent_store &ps, const std::string &path, const std::string &seed_from = "")
{
    if (!ps.requested_size || ps.ready_to_use) return;
    ps.data = malloc(ps.requested_size);
    FILE *f = fopen(path.c_str(), "rb");
    if (!f && !seed_from.empty()) {
        if (FILE *sf = fopen(seed_from.c_str(), "rb")) {
            [[maybe_unused]] size_t n = fread(ps.data, 1, ps.requested_size, sf);
            fclose(sf);
            printf("  seeded store %s from %s (%llu bytes) -- golden not written back\n",
                   path.c_str(), seed_from.c_str(), static_cast<unsigned long long>(ps.requested_size));
            ps.actual_size = ps.requested_size; ps.ready_to_use = true;
            snprintf(ps.filename, sizeof(ps.filename), "%s", path.c_str());
            return;
        }
    }
    if (f) {
        [[maybe_unused]] size_t n = fread(ps.data, 1, ps.requested_size, f);
        fclose(f);
        printf("  loaded store %s (%llu bytes)\n", path.c_str(), static_cast<unsigned long long>(ps.requested_size));
    } else {
        memset(ps.data, ps.fill_value, ps.requested_size);
        if (ps.init_data && ps.init_data_size)
            memcpy(ps.data, ps.init_data,
                   ps.init_data_size < ps.requested_size ? ps.init_data_size : ps.requested_size);
        printf("  seeded store %s (%llu bytes)\n", path.c_str(), static_cast<unsigned long long>(ps.requested_size));
    }
    ps.actual_size = ps.requested_size;
    ps.ready_to_use = true;
    snprintf(ps.filename, sizeof(ps.filename), "%s", path.c_str());
}

} // namespace

void flush_store(persistent_store &ps)
{
    if (!ps.ready_to_use || !ps.data || !ps.filename[0]) return;
    if (FILE *f = fopen(ps.filename, "wb")) {
        fwrite(ps.data, 1, ps.actual_size, f);
        fclose(f);
        ps.dirty = false;
        printf("  flushed store %s\n", ps.filename);
    }
}

// Split "/a/b/c.ngp" -> dir "/a/b", name "c.ngp", stem "c".
void split_path(const std::string &full, std::string &dir, std::string &name, std::string &stem)
{
    size_t slash = full.find_last_of("/\\");
    if (slash == std::string::npos) { dir = "."; name = full; }
    else { dir = full.substr(0, slash); name = full.substr(slash + 1); }
    size_t dot = name.find_last_of('.');
    stem = (dot == std::string::npos) ? name : name.substr(0, dot);
}

namespace {

static bool analog_pseudo(const std::string &name, std::string &axis, u32 &value)
{
    if (name == "trig_l" || name == "trig_r" || name == "left_trigger" || name == "right_trigger") {
        axis = name;
        value = 0xFFFF;
        return true;
    }
    static constexpr struct { const char *suffix, *axis; u32 value; } pushes[] = {
        {"_left", "_x", 0x0000}, {"_right", "_x", 0xFFFF}, {"_up", "_y", 0x0000}, {"_down", "_y", 0xFFFF}};
    for (const auto &push : pushes) {
        const size_t length = std::strlen(push.suffix);
        if (name.size() > length && name.compare(name.size() - length, length, push.suffix) == 0) {
            axis = name.substr(0, name.size() - length) + push.axis;
            value = push.value;
            return true;
        }
    }
    return false;
}

} // namespace

bool press_analog(JSM_CONTROLLER &controller, const std::string &name)
{
    std::string axis;
    u32 value = 0;
    const bool pseudo = analog_pseudo(name, axis, value);
    for (HID_analog_axis &target : controller.analog_axes) {
        if (pseudo ? axis != target.name : name != target.name) continue;
        target.virtual_value = pseudo ? value : target.max;
        target.virtual_active = 1;
        return true;
    }
    return false;
}

physical_io_device *g_gun_pio = nullptr;
bool gun_pseudo(const std::string &name, JSM_LIGHTGUN &lg)
{
    if (name == "gun_trigger") { lg.aim.trigger = 1; return true; }
    if (name == "gun_reload") { lg.aim.trigger = 1; lg.aim.onscreen = 0; return true; }
    if (name == "gun_left") { lg.aim.x = std::max(0, lg.aim.x - 80); return true; }
    if (name == "gun_right") { lg.aim.x = std::min(639, lg.aim.x + 80); return true; }
    if (name == "gun_up") { lg.aim.y = std::max(0, lg.aim.y - 80); return true; }
    if (name == "gun_down") { lg.aim.y = std::min(479, lg.aim.y + 80); return true; }
    return false;
}
void apply_inputs(const std::vector<physical_io_device *> &pads, const run_config &cfg, u64 from, u64 frame)
{
    for (auto *pad : pads) {
        if (!pad) continue;
        for (HID_digital_button &button : pad->controller.digital_buttons) {
            button.virtual_state = 0;
            button.resolve_input();
        }
        for (HID_analog_axis &axis : pad->controller.analog_axes) {
            axis.virtual_active = 0;
            axis.resolve_input();
        }
    }
    if (g_gun_pio) gun_idle(g_gun_pio->lightgun);
    for (auto &win : cfg.inputs) {
        if (frame < win.start || from > win.end) continue;
        if (g_gun_pio && gun_pseudo(win.button, g_gun_pio->lightgun)) continue;
        if (win.player < 0 || win.player >= static_cast<i32>(pads.size()) || !pads[win.player]) continue;
        if (win.analog_raw >= 0) {
            auto &controller = pads[win.player]->controller;
            for (size_t index = 0; index < controller.analog_axes.size(); index++)
                if (win.button == controller.analog_axes[index].name) {
                    HID_analog_axis &axis = controller.analog_axes[index];
                    axis.virtual_value = static_cast<u16>(win.analog_raw);
                    axis.virtual_active = 1;
                    break;
                }
            continue;
        }
        auto &controller = pads[win.player]->controller;
        if (press_analog(controller, win.button)) continue;
        for (size_t index = 0; index < controller.digital_buttons.size(); index++) {
            if (win.button == controller.digital_buttons[index].name) {
                controller.digital_buttons[index].virtual_state = 1;
                break;
            }
        }
    }
    for (physical_io_device *pad : pads) {
        if (!pad) continue;
        for (HID_digital_button &button : pad->controller.digital_buttons) button.resolve_input();
        for (HID_analog_axis &axis : pad->controller.analog_axes)
            if (axis.virtual_active) axis.resolve_input();
    }
}

void apply_inputs(const std::vector<physical_io_device *> &pads, const run_config &cfg, u64 frame)
{
    apply_inputs(pads, cfg, frame, frame);
}
void apply_inputs(physical_io_device *pad, const run_config &cfg, u64 frame)
{
    std::vector<physical_io_device *> pads{pad};
    apply_inputs(pads, cfg, frame);
}

bool g_shots_through_host = false;
#if EMUSYNE_HAS_CORE(xbox)
const bool g_xbox_scans_every_frame = [] {
    const char *eyes = std::getenv("NVXX_STEREO");
    return eyes && std::atoi(eyes) > 0;
}();
#endif
namespace {
struct png_job {
    std::string path;
    u32 width{}, height{};
    std::vector<u8> rgba;
};
// The writer: one thread, started at the first still, never torn down (flushed at exit). At most
// MAX_QUEUED stills wait (~3.7 MB each at 720p); more, and the caller waits for room.
struct png_writer {
    static constexpr size_t MAX_QUEUED = 24;
    std::mutex lock;
    std::condition_variable changed;
    std::deque<png_job> jobs;
    bool writing{};
    png_writer() {
        std::thread([this] { run(); }).detach();
        std::atexit([] { flush_png_writes(); });
    }
    void run() {
        for (;;) {
            png_job job;
            {
                std::unique_lock held(lock);
                changed.wait(held, [&] { return !jobs.empty(); });
                job = std::move(jobs.front());
                jobs.pop_front();
                writing = true;
            }
            changed.notify_all();
            // EMUSYNE_SHOTS_PPM=1: binary PPM (RGB, no encoding) in place of PNG (the name's .png made
            // .ppm): stills of every frame without the writer falling behind (a 720p PNG ~100 ms, run-
            // length TGA ~40, this ~3).
            static const bool ppm = std::getenv("EMUSYNE_SHOTS_PPM") != nullptr;
            bool ok;
            if (ppm) {
                std::string path = job.path;
                if (path.size() > 4 && path.compare(path.size() - 4, 4, ".png") == 0) path.replace(path.size() - 4, 4, ".ppm");
                const size_t pixels = size_t{job.width} * job.height;
                std::vector<u8> rgb(pixels * 3);
                for (size_t i = 0; i < pixels; ++i) {
                    rgb[3 * i] = job.rgba[4 * i];
                    rgb[3 * i + 1] = job.rgba[4 * i + 1];
                    rgb[3 * i + 2] = job.rgba[4 * i + 2];
                }
                ok = false;
                if (FILE *f = std::fopen(path.c_str(), "wb")) {
                    std::fprintf(f, "P6\n%u %u\n255\n", job.width, job.height);
                    ok = std::fwrite(rgb.data(), 1, rgb.size(), f) == rgb.size();
                    ok = std::fclose(f) == 0 && ok;
                }
            } else {
                ok = stbi_write_png(job.path.c_str(), static_cast<i32>(job.width), static_cast<i32>(job.height), 4, job.rgba.data(),
                                    static_cast<i32>(job.width * 4)) != 0;
            }
            if (!ok) fprintf(stderr, "[headless] could not write the still %s\n", job.path.c_str());
            {
                const std::lock_guard held(lock);
                writing = false;
            }
            changed.notify_all();
        }
    }
};
png_writer &writer() {
    static png_writer *w = new png_writer; // never destroyed: its thread outlives static destruction
    return *w;
}
} // namespace

bool write_png_later(const char *path, u32 width, u32 height, const void *rgba) {
    if (!path || !rgba || !width || !height) return false;
    png_job job;
    job.path = path;
    job.width = width;
    job.height = height;
    job.rgba.resize(size_t{width} * height * 4);
    std::memcpy(job.rgba.data(), rgba, job.rgba.size());
    png_writer &w = writer();
    {
        std::unique_lock held(w.lock);
        w.changed.wait(held, [&] { return w.jobs.size() < png_writer::MAX_QUEUED; });
        w.jobs.push_back(std::move(job));
    }
    w.changed.notify_all();
    return true;
}

void flush_png_writes() {
    png_writer &w = writer();
    std::unique_lock held(w.lock);
    w.changed.wait(held, [&] { return w.jobs.empty() && !w.writing; });
}

bool write_png(const char *path, u32 width, u32 height, const void *rgba) {
    if (!g_shots_through_host) return write_png_later(path, width, height, rgba);
    shot_png_request request{};
    snprintf(request.path, sizeof(request.path), "%s", path);
    request.rgba = rgba;
    request.width = static_cast<i32>(width);
    request.height = static_cast<i32>(height);
    return el1::call_host_service(el1::host_service::shot_png, &request) == 0 && request.ok;
}

// Render the current frame to a PNG (+ optional CRC). Cores with multiple displays (NDS: Top +
// Bottom) are composited stacked vertically into one image (they share a common width). out_w/out_h
// receive the composited size.
// FRAME_MEANS=1 (a debugging aid): every frame's picture, its mean red, green and blue and the share of
// its pixels strongly red, green or blue (one channel over 120 and twice the others), from every 8th
// pixel: brief full-screen flashes a still every so many frames misses.
void frame_mean(jsm_system *sys, const std::vector<physical_io_device *> &disps, const run_config &cfg, u64 frame, void *rgba)
{
    u32 W = 0, y = 0;
    for (auto *d : disps) {
        u32 w = 0, h = 0;
        present_dims(d, cfg.kind, w, h);
        if (W == 0) W = w;
        u32 outcols = 0, outrows = 0; bool updated_uv = false;
        jsm_present(sys, cfg.kind, *d, static_cast<u8 *>(rgba) + static_cast<size_t>(y) * W * 4, 0, 0, W, h, nullptr, outcols, outrows, updated_uv);
        y += h;
    }
    const u8 *px = static_cast<const u8 *>(rgba);
    u64 sum[3]{}, strong[3]{}, n = 0;
    for (u64 i = 0; i < static_cast<u64>(W) * y; i += 8, ++n) {
        const u8 c[3] = {px[4 * i], px[4 * i + 1], px[4 * i + 2]};
        for (u32 k = 0; k < 3; ++k) {
            sum[k] += c[k];
            if (c[k] > 120 && c[k] > 2 * c[(k + 1) % 3] && c[k] > 2 * c[(k + 2) % 3]) ++strong[k];
        }
    }
    if (!n) return;
    printf("[frame-mean] f%05llu rgb %3llu %3llu %3llu strong %3llu%% %3llu%% %3llu%%\n", static_cast<unsigned long long>(frame),
           static_cast<unsigned long long>(sum[0] / n), static_cast<unsigned long long>(sum[1] / n), static_cast<unsigned long long>(sum[2] / n),
           static_cast<unsigned long long>(100 * strong[0] / n), static_cast<unsigned long long>(100 * strong[1] / n),
           static_cast<unsigned long long>(100 * strong[2] / n));
}

void save_shot(jsm_system *sys, const std::vector<physical_io_device *> &disps, const run_config &cfg,
               u64 frame, void *rgba, u32 &out_w, u32 &out_h)
{
    u32 W = 0, y = 0;
    for (auto *d : disps) {
        u32 w = 0, h = 0;
        present_dims(d, cfg.kind, w, h);
        if (W == 0) W = w; // common stride = first display's width
        u32 outcols = 0, outrows = 0; bool updated_uv = false;
        // place this display's image at row `y`, stride W -> screens end up stacked top-to-bottom
        jsm_present(sys, cfg.kind, *d, static_cast<u8 *>(rgba) + static_cast<size_t>(y) * W * 4,
                    0, 0, W, h, nullptr, outcols, outrows, updated_uv);
        y += h;
    }
    out_w = W; out_h = y;

    { // blank-frame stat
        const u32 *px = static_cast<const u32 *>(rgba);
        u32 first = px[0]; bool uniform = true;
        for (u32 i = 1; i < W * y; i++) { if (px[i] != first) { uniform = false; break; } }
        printf("  [shot f%llu] %ux%u uniform=%d px0=%08X\n",
               static_cast<unsigned long long>(frame), W, y, uniform ? 1 : 0, first);
    }
    if (cfg.crc) {
        u32 c = crc32_buf(rgba, static_cast<size_t>(W) * y * 4);
        u8 avg = 0; u64 ph = frame_dhash(rgba, W, y, avg);
        printf("CRC f%05llu %08X %ux%u PH %016llx %02x\n",
               static_cast<unsigned long long>(frame), c, W, y, static_cast<unsigned long long>(ph), avg);
    }
    char path[512];
    snprintf(path, sizeof(path), "%s_f%05llu.png", cfg.out_prefix.c_str(), static_cast<unsigned long long>(frame));
    if (write_png(path, W, y, rgba)) printf("  wrote %s\n", path);
    else printf("  FAILED to write %s\n", path);
}

namespace {

// A PS1 .cue / Dreamcast .gdi is a playlist that references track files by name.

bool ends_with_ci(const std::string &s, const char *suf) {
    size_t n = strlen(suf);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; i++)
        if (tolower(static_cast<u8>(s[s.size() - n + i])) != tolower(static_cast<u8>(suf[i]))) return false;
    return true;
}

// Add the cue/gdi playlist (as files[0]) plus every track file it names, all from the playlist dir.
void mfs_add_playlist(multi_file_set *mfs, const std::string &path, bool gdi) {
    namespace fs = std::filesystem;
    fs::path fp = path;
    std::string dir = fp.parent_path().string(); if (dir.empty()) dir = ".";
    mfs->clear();
    mfs->add(fp.filename().string().c_str(), dir.c_str());
    if (mfs->files.empty() || mfs->files[0].buf.size == 0) return;
    const char *p = static_cast<const char *>(mfs->files[0].buf.ptr), *end = p + mfs->files[0].buf.size;
    char line[512];
    auto next = [&]() -> bool {
        if (p >= end) return false;
        while (p < end && (*p == '\n' || *p == '\r')) p++;
        if (p >= end) return false;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        size_t i = 0;
        while (p < end && *p != '\n' && *p != '\r') { if (i + 1 < sizeof line) line[i++] = *p; p++; }
        line[i] = 0; return true;
    };
    while (next()) {
        if (!line[0]) continue;
        char fn[256] = {0};
        if (gdi) { // "trackno startlba type sectorsize filename offset" (filename may be quoted w/ spaces)
            i32 a, b, c, consumed = 0; u32 u;
            if (sscanf(line, "%d %u %d %d %n", &a, &u, &b, &c, &consumed) >= 4 && consumed > 0) {
                const char *q = line + consumed; while (*q == ' ' || *q == '\t') q++;
                size_t fi = 0;
                if (*q == '"') { for (q++; *q && *q != '"' && fi + 1 < sizeof fn;) fn[fi++] = *q++; }
                else { for (; *q && *q != ' ' && *q != '\t' && fi + 1 < sizeof fn;) fn[fi++] = *q++; }
                fn[fi] = 0;
                if (fn[0]) mfs->add(fn, dir.c_str());
            }
        } else { // cue: FILE "name" BINARY
            if (!strncmp(line, "FILE", 4) && sscanf(line, "FILE \"%255[^\"]\"", fn) == 1) mfs->add(fn, dir.c_str());
        }
    }
}

void mfs_add_folder(multi_file_set *mfs, const std::string &path) {
    namespace fs = std::filesystem;
    mfs->clear();
    std::vector<fs::path> files;
    std::error_code ec;
    for (auto &e : fs::directory_iterator(path, ec)) if (e.is_regular_file()) files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (auto &f : files) mfs->add(f.filename().string().c_str(), f.parent_path().string().c_str());
}

} // namespace

bool build_rom_mfs(multi_file_set *mfs, const std::string &path, chd_async_owner *owner) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!game_files_folder(path).empty()) return mfs_add_xiso_path(mfs, path.c_str()); // a game's files in a folder
    if (fs::is_directory(path, ec)) { mfs_add_folder(mfs, path); return !mfs->files.empty(); }
    if (!fs::is_regular_file(path, ec)) { printf("ROM not found: %s\n", path.c_str()); return false; }
    if (ends_with_ci(path, ".cue")) { mfs_add_playlist(mfs, path, false); return mfs->files.size() > 0; }
    if (ends_with_ci(path, ".gdi")) { mfs_add_playlist(mfs, path, true);  return mfs->files.size() > 0; }
    // A .chd is a CD's or a DVD's by its metadata: a DVD's is an Xbox disc.
    if (ends_with_ci(path, ".chd")) {
        if (chd_contents(path.c_str()) == chd_holds::dvd) return mfs_add_xiso_path(mfs, path.c_str());
        return mfs_add_chd_path(mfs, path.c_str(), owner);
    }
    // An Xbox game disc shares .iso with every other disc: its XDVDFS descriptor tells them apart.
    u64 partition{}, partition_bytes{};
    if (xbox360_game_content::add_title_package(*mfs, path)) return true;
    if (ends_with_ci(path, ".xiso") || compressed_disc_name(path.c_str()) ||
        (ends_with_ci(path, ".iso") && xiso_game_partition(path.c_str(), partition, partition_bytes)))
        return mfs_add_xiso_path(mfs, path.c_str());
    fs::path fp = path;
    std::string dir = fp.parent_path().string(); if (dir.empty()) dir = ".";
    mfs->clear();
    mfs->add(fp.filename().string().c_str(), dir.c_str());
    return !mfs->files.empty() && mfs->files[0].buf.size > 0;
}

namespace {

static void replace_configuration_assignment(
        std::vector<configuration_assignment> &assignments,
        configuration_assignment replacement)
{
    for (configuration_assignment &assignment : assignments) {
        if (assignment.field_id != replacement.field_id) continue;
        assignment = std::move(replacement);
        return;
    }
    assignments.push_back(std::move(replacement));
}

} // namespace

bool resolve_headless_construction(run_config &cfg)
{
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode(cfg.kind);
    if (!mode) {
        printf("selected core has no hardware catalog mode\n");
        return false;
    }

    configuration_error error;
    std::vector<configuration_assignment> assignments;
    const core_family_description *family =
            catalog.find_core_family_for_mode(mode->id);
    if (!family) {
        printf("core mode has no registered family\n");
        return false;
    }
    if (cfg.has_construction_request) {
        if (!cfg.construction_request.mode
            || cfg.construction_request.mode->system != cfg.kind) {
            printf("construction request mode does not match selected core\n");
            return false;
        }
        assignments = configuration_assignments_from_resolved(
                cfg.construction_request.configuration);
    }

    for (const auto &field_value : cfg.machine_values) {
        configuration_assignment assignment;
        if (!make_configuration_assignment(
                    *mode, {field_value.first}, field_value.second,
                    assignment, error)) {
            printf("invalid machine field %s=%s: %s\n",
                   field_value.first.c_str(), field_value.second.c_str(),
                   error.message.c_str());
            return false;
        }
        replace_configuration_assignment(assignments, std::move(assignment));
    }

    machine_construction_request request;
    if (!make_machine_construction_request(
                catalog, family->id, mode->id,
                assignments, request, error)) {
        printf("cannot resolve machine construction: %s\n", error.message.c_str());
        return false;
    }
    cfg.construction_request = request;
    cfg.has_construction_request = true;
    // A run's presses are given by frame, and an Xbox 360's were made for its sign-in screen and the dashboard before the
    // game: both stay unless the run asks for the app's defaults (--option xbox360_sign_in=1 --option xbox360_start_up=1).
    if (cfg.kind == jsm::systems::XBOX360)
        for (const char *key : {"xbox360_sign_in", "xbox360_start_up"})
            if (std::none_of(cfg.options.begin(), cfg.options.end(), [&](const auto &given) { return given.first == key; }))
                cfg.options.emplace_back(key, 0);
    // No --bios: the firmware library's folder for this machine (~/Documents/emu/bios/<id>, as the
    // GUI's settings lay them out; else ~/Documents/<id>, the GUI's own default), where it exists.
    if (cfg.bios_dir.empty() && request.mode->firmware) {
        const char *home = std::getenv("HOME");
        const std::string id(request.mode->firmware->directory_id);
        for (const char *under : {"/Documents/emu/bios/", "/Documents/"})
            if (home && std::filesystem::is_directory(std::string(home) + under + id)) {
                cfg.bios_dir = std::string(home) + under + id;
                printf("firmware from %s (the library's; --bios picks another)\n", cfg.bios_dir.c_str());
                break;
            }
    }
    printf("machine %.*s schema %u config=%016llx construction=%016llx\n",
           static_cast<i32>(request.mode->id.value.size()), request.mode->id.value.data(),
           request.configuration.schema_version,
           static_cast<unsigned long long>(request.configuration.hash),
           static_cast<unsigned long long>(request.hash));
    return true;
}

const resource_reference_description *launch_resource_for_path(const run_config &cfg, std::string_view path) {
    if (!cfg.construction_request.mode) return nullptr;
    const hardware_catalog &catalog = get_hardware_catalog();
    const std::string extension = launch_extension(path);
    const resource_reference_description *match =
        catalog.find_launch_resource_for_file_extension(*cfg.construction_request.mode, extension);
    if (!match && cfg.construction_request.mode->launch_resources.size() == 1)
        match = &cfg.construction_request.mode->launch_resources.front();
    // A hard disk xemu keeps raw (.bin, .img): the slot for the machine's own disk, whatever the extension.
    if (!match && qcow2_host::is_raw_xbox_disk(std::string(path)))
        for (const resource_reference_description &reference : cfg.construction_request.mode->launch_resources)
            if (const resource_description *resource = catalog.find_resource(reference.device_type_id, reference.resource_id);
                resource && resource->frontend_disk)
                return &reference;
    return match;
}

const resource_description *launch_resource_description(const run_config &cfg, std::string_view slot_id) {
    if (!cfg.construction_request.mode) return nullptr;
    const hardware_catalog &catalog = get_hardware_catalog();
    const resource_reference_description *reference = catalog.find_launch_resource(*cfg.construction_request.mode,
        {slot_id});
    return reference ? catalog.find_resource(reference->device_type_id, reference->resource_id) : nullptr;
}

bool set_headless_port_device(emulation_session &devices, device_instance_id root_id, const std::string &port_path,
    const std::string &device_type_id, session_error &error) {
    if (port_path.find('/') == std::string::npos)
        return devices.set_port_device_type(root_id, catalog_id{port_path.c_str()}, catalog_id{device_type_id.c_str()},
                                            error);
    peripheral_profile profile;
    profile.entries.push_back({.port_path = port_path, .device_type_id = device_type_id});
    return devices.apply_peripheral_profile(root_id, profile, error);
}

bool attach_headless_resource(machine_instance &machine, const run_config &cfg, std::string_view slot_id,
    const std::string &path, config_apply_phase phase, multi_file_set &backing) {
    if (!machine.system || !machine.devices || !cfg.construction_request.mode) {
        printf("--resource requires a cataloged core mode\n");
        return false;
    }
    resource_binding_target target;
    session_error error;
    if (!machine.devices->resolve_launch_resource(*cfg.construction_request.mode, {slot_id}, phase, target, error)) {
        printf("resource %.*s: %s\n", static_cast<i32>(slot_id.size()), slot_id.data(), error.message.c_str());
        return false;
    }
    auto *pio = static_cast<physical_io_device *>(target.interface->resolved_object());
    if (!pio) return false;

    switch (pio->kind) {
        case HID_CART_PORT:
            if (!pio->cartridge_port.load_cart) return false;
            if (phase == CAP_runtime && pio->cartridge_port.unload_cart)
                pio->cartridge_port.unload_cart(machine.system.get());
            pio->cartridge_port.load_cart(machine.system.get(), backing, *pio);
            break;
        case HID_DISC_DRIVE: {
            if (!pio->disc_drive.insert_disc) return false;
            const bool cycle = !pio->disc_drive.door_open;
            if (cycle && pio->disc_drive.open_drive) pio->disc_drive.open_drive(machine.system.get());
            if (phase == CAP_runtime && pio->disc_drive.remove_disc) pio->disc_drive.remove_disc(machine.system.get());
            pio->disc_drive.insert_disc(machine.system.get(), *pio, backing);
            if (cycle && pio->disc_drive.close_drive) pio->disc_drive.close_drive(machine.system.get());
            break;
        }
        case HID_AUDIO_CASSETTE:
            if (!pio->audio_cassette.insert_tape) return false;
            if (phase == CAP_runtime && pio->audio_cassette.remove_tape)
                pio->audio_cassette.remove_tape(machine.system.get());
            pio->audio_cassette.insert_tape(machine.system.get(), *pio, backing, nullptr);
            break;
        default:
            printf("resource %.*s has no media interface\n", static_cast<i32>(slot_id.size()), slot_id.data());
            return false;
    }
    if (target.resource->map_host_file && !pio->disc_drive.media_present) return false;

    if (!machine.devices->record_resource_binding(*cfg.construction_request.mode, {slot_id}, path, phase, error)) {
        printf("resource %.*s: %s\n", static_cast<i32>(slot_id.size()), slot_id.data(), error.message.c_str());
        return false;
    }
    return true;
}

bool bind_headless_resource(machine_instance &machine, const run_config &cfg, std::string_view slot_id,
    const std::string &path, config_apply_phase phase, std::vector<std::unique_ptr<multi_file_set>> &backings,
    chd_async_owner *async_owner) {
    if (!machine.devices || !cfg.construction_request.mode) {
        printf("--resource requires a cataloged core mode\n");
        return false;
    }
    resource_binding_target target;
    session_error error;
    if (!machine.devices->resolve_launch_resource(*cfg.construction_request.mode, {slot_id}, phase, target, error)) {
        printf("resource %.*s: %s\n", static_cast<i32>(slot_id.size()), slot_id.data(), error.message.c_str());
        return false;
    }
    auto *pio = static_cast<physical_io_device *>(target.interface->resolved_object());
    if (!pio) return false;

    auto backing = std::make_unique<multi_file_set>();
    backing->chd_mode = cfg.chd_mode;
    backing->prefer_mmap = cfg.chd_mode != CHD_TO_RAM;
    bool opened = false;
    std::string refusal;
    if (target.resource->map_host_file) {
        std::filesystem::path file_path(path);
        std::error_code path_error;
        // A hard disk xemu keeps raw (.bin, .img) is taken whatever its extension.
        if (std::filesystem::is_regular_file(file_path, path_error) && !path_error &&
            (get_hardware_catalog().resource_accepts_file_extension(*target.resource, launch_extension(file_path)) ||
             (target.resource->frontend_disk && qcow2_host::is_raw_xbox_disk(path)))) {
            std::filesystem::path parent = file_path.parent_path();
            if (parent.empty()) parent = ".";
            u64 offset = 0;
            u64 size = 0;
            bool valid = true;
            if (machine_container::is_container_path(path))
                valid = machine_container::disk_region(path, offset, size);
            if (target.resource->frontend_disk) {
                if (!qcow2_host::is_xbox_hard_disk(path)) refusal = "it is not an Xbox hard disk (QCOW2, or a raw image)";
                else {
                    backing->add_reference(file_path.filename().string().c_str(), parent.string().c_str());
                    std::string note;
                    opened = backing->files.size() == 1 && backing->files.front().reference_only &&
                             qcow2_disk_attach(backing.get(), path.c_str(), std::string(target.resource->label).c_str(),
                                               cfg.session_disk, note, refusal);
                }
            } else {
                if (valid && size)
                    backing->add_reference(file_path.filename().string().c_str(), parent.string().c_str(), offset, size);
                else if (valid)
                    backing->add_reference(file_path.filename().string().c_str(), parent.string().c_str());
                opened = backing->files.size() == 1 && backing->files.front().reference_only;
            }
        } else if (path_error || !std::filesystem::exists(file_path, path_error)) {
            refusal = "there is no such file";
        } else if (!std::filesystem::is_regular_file(file_path, path_error)) {
            refusal = "it is not a file";
        } else {
            refusal = "this slot does not take " +
                      (file_path.extension().empty() ? std::string("files without an extension")
                                                     : file_path.extension().string() + " files") +
                      (target.resource->frontend_disk ? " (a raw Xbox hard disk is taken whatever its extension)" : "");
        }
    } else if (std::error_code folder_error; cfg.kind == jsm::systems::XBOX && game_files_folder(path).empty() &&
                                                std::filesystem::is_directory(path, folder_error)) {
        // A folder in the Xbox's DVD drive that holds no game's files: its songs as an audio CD.
        std::string note;
        opened = audio_cd::from_folder(path, audio_cd::open_builtin, *backing, refusal, note);
        if (!note.empty()) printf("audio CD %s: %s\n", path.c_str(), note.c_str());
    } else if (ends_with_ci(path, ".chd") &&
               !(refusal = cfg.kind == jsm::systems::XBOX ? xiso_refusal(path.c_str())
                           : chd_contents(path.c_str()) == chd_holds::dvd ? "it is a DVD's CHD, not a CD's" : "").empty()) {
        // The Xbox's drive reads DVDs, the other systems' drives CDs.
    } else {
        opened = build_rom_mfs(backing.get(), path, async_owner);
    }
    if (!opened) {
        if (!refusal.empty())
            printf("resource %.*s: %s is not opened: %s\n", static_cast<i32>(slot_id.size()), slot_id.data(),
                   path.c_str(), refusal.c_str());
        else printf("resource %.*s: cannot read %s\n", static_cast<i32>(slot_id.size()), slot_id.data(), path.c_str());
        return false;
    }

    if (!attach_headless_resource(machine, cfg, slot_id, path, phase, *backing)) return false;
    backings.push_back(std::move(backing));
    printf("bound resource %.*s = %s\n", static_cast<i32>(slot_id.size()), slot_id.data(), path.c_str());
    return true;
}

void apply_live_rtc_epoch(headless_machine_owner &machine, i64 epoch) {
    if (epoch < 0) return;
    physical_io_device *pio = find_live_io(machine, HID_RTC);
    if (!pio) {
        printf("--rtc: this core exposes no RTC pio\n");
        return;
    }
    time_t time_value = static_cast<time_t>(epoch);
    struct tm local = *localtime(&time_value);
    rtc_datetime &datetime = pio->rtc.user;
    datetime.year = static_cast<u16>(local.tm_year + 1900);
    datetime.month = static_cast<u8>(local.tm_mon + 1);
    datetime.day = static_cast<u8>(local.tm_mday);
    datetime.hour = static_cast<u8>(local.tm_hour);
    datetime.minute = static_cast<u8>(local.tm_min);
    datetime.second = static_cast<u8>(local.tm_sec);
    datetime.weekday = static_cast<u8>(local.tm_wday);
    if (int64_t offset{}; local_utc_offset(time_value, offset)) pio->rtc.utc_offset = offset;
    pio->rtc.source = RTC_SOURCE_USER;
    pio->rtc.wall_valid = true;
    pio->rtc.reseed = true;
}

std::string headless_x360_shader_pack(const run_config &cfg) {
    if (const char *given = test_env("XBOX360_SHADER_PACK")) return std::strcmp(given, "0") ? given : "";
    // The GUI's: <its settings folder>/shaders/<the system's label>/<the disc's name>, each name with
    // what a file name cannot hold made '_' (full_sys.cpp game_folder), so both build ahead what
    // either drew. A boot with no disc has none.
    std::string disc, dir, name, stem;
    for (const auto &[slot, path] : cfg.resource_values)
        if (slot == "disc") disc = path;
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(cfg.kind);
    if (disc.empty() || !mode) return {};
    // app_settings.cpp installed_ini_path's folder.
#if defined(_WIN32)
    const char *base = std::getenv("APPDATA");
    if (!base || !*base) return {};
    std::string folder = std::string(base) + "/emusyne-emu/shaders";
#elif defined(__APPLE__)
    const char *home = std::getenv("HOME");
    if (!home || !*home) return {};
    std::string folder = std::string(home) + "/Library/Application Support/emusyne-emu/shaders";
#else
    const char *xdg = std::getenv("XDG_CONFIG_HOME"), *home = std::getenv("HOME");
    if ((!xdg || !*xdg) && (!home || !*home)) return {};
    std::string folder = xdg && *xdg ? std::string(xdg) + "/emusyne-emu/shaders" : std::string(home) + "/.config/emusyne-emu/shaders";
#endif
    split_path(disc, dir, name, stem);
    for (const std::string_view piece : {std::string_view(mode->label), std::string_view(stem)}) {
        std::string out;
        for (const char c : piece) out += static_cast<u8>(c) < 0x20 || c == 0x7f || std::strchr("<>:\"/\\|?*", c) ? '_' : c;
        out.erase(0, out.find_first_not_of(' ') == std::string::npos ? out.size() : out.find_first_not_of(' '));
        if (out.size() > 100) out.resize(100);
        if (!out.empty()) folder += "/" + out;
    }
    return folder;
}

std::string headless_game_stem(const run_config &cfg) {
    std::string dir, name, stem;
    if (cfg.kind != jsm::systems::XBOX) {
        split_path(cfg.rom_path, dir, name, stem);
        return stem;
    }
    for (const auto &[slot, path] : cfg.resource_values)
        if (slot == "disc") split_path(path, dir, name, stem);
    return stem;
}

std::vector<std::pair<std::string, i32>> recording_options(const run_config &cfg)
{
    auto options = cfg.options;
    if (cfg.has_construction_request && cfg.construction_request.mode)
        for (const core_option_description &option : cfg.construction_request.mode->options) {
            if (!option.record || !option.has_legacy_value) continue;
            const std::string key(option.id.value);
            if (std::none_of(options.begin(), options.end(), [&](const auto &given) { return given.first == key; }))
                options.emplace_back(key, static_cast<i32>(option.default_integer));
        }
    return options;
}

i32 run_option_value(const run_config &cfg, std::string_view id, i32 fallback)
{
    i32 value = fallback;
    if (const core_option_description *option = run_option_description(cfg.kind, id))
        value = static_cast<i32>(option->default_integer);
    for (const auto &entry : cfg.options)
        if (entry.first == id) value = entry.second;
    return value;
}

void reconcile_headless_stores(headless_machine_owner &machine, const run_config &cfg,
    headless_store_tracker &tracker) {
    std::vector<persistent_store *> current;
    for (physical_io_device *pio : live_pios(machine)) {
        persistent_store *store = pio_store(*pio);
        if (!store || !store->requested_size || std::find(current.begin(), current.end(), store) != current.end())
            continue;
        current.push_back(store);
    }

    for (persistent_store *store : tracker.active) {
        if (std::find(current.begin(), current.end(), store) != current.end()) continue;
        flush_store(*store);
        free(store->data);
        store->data = nullptr;
        store->actual_size = 0;
        store->ready_to_use = false;
        store->dirty = false;
    }

    for (physical_io_device *pio : live_pios(machine)) {
        persistent_store *store = pio_store(*pio);
        if (!store || !store->requested_size || store->ready_to_use) continue;
        if (pio->kind == HID_REMOVABLE_STORAGE) {
            const char *slot = pio->removable_storage.slot_id[0] ? pio->removable_storage.slot_id : "1";
            if (cfg.kind == jsm::systems::XBOX && cfg.saves_base.empty()) {
                if (cfg.replay_file.empty()) continue;
                const std::filesystem::path dir = std::filesystem::temp_directory_path() / "emusyne_replay_cards";
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                std::filesystem::path blank;
                static u64 sequence{};
                do blank = dir / ("blank_" + std::to_string(::getpid()) + "_" + std::to_string(++sequence) + "_" + slot + ".bin");
                while (std::filesystem::exists(blank));
                ready_store(*store, blank.string(), {});
                continue;
            }
            std::string path;
            if (!cfg.saves_base.empty() && jsm_memcard::core_dir(cfg.kind)) {
                std::string dir = cfg.saves_base + "/" + jsm_memcard::core_dir(cfg.kind);
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                bool per_game = false;
                if (pio->removable_storage.per_game_capable) {
                    if (cfg.kind == jsm::systems::DREAMCAST)
                        per_game = run_option_value(cfg, "vmu_a1_per_game", 0) != 0;
                    else if (cfg.kind == jsm::systems::PS1 || cfg.kind == jsm::systems::PS1_PAL)
                        per_game = run_option_value(cfg, "ps1_memcard_per_game", 1) != 0;
                    else if (cfg.kind == jsm::systems::XBOX)
                        per_game = true;
                }
                if (per_game && cfg.kind == jsm::systems::XBOX && tracker.rom_stem.empty()) continue;
                const char *scope = per_game ? tracker.rom_stem.c_str() : "System";
                path = dir + "/" + jsm_memcard::basename(cfg.kind, slot, scope);
            } else {
                path = cfg.out_prefix + " - " + slot + ".mcd";
            }
            std::string seed;
            if (!cfg.vmu_seed.empty() && !tracker.vmu_seed_used) {
                seed = cfg.vmu_seed;
                tracker.vmu_seed_used = true;
            }
            ready_store(*store, path, seed);
        } else {
            const char *extension = store->ext[0] ? store->ext : "sram";
            ready_store(*store, cfg.out_prefix + "." + extension);
        }
    }
    tracker.active = std::move(current);
    if (machine.system()) machine.system()->persistent_stores_bound();
}

headless_machine_owner construct_headless_machine(run_config &cfg) {
    headless_machine_owner owner;
    if (!resolve_headless_construction(cfg)) return owner;

    configuration_error error;
    owner.cataloged = construct_machine(cfg.construction_request, error,
        machine_runtime_config{.pc_min_mhz = cfg.pc_min_mhz, .pc_target_mhz = cfg.pc_target_mhz,
                               .pc_dynamic = cfg.pc_dynamic, .pc_dynamic_paced = cfg.pc_dynamic_paced,
                               .xbox_dynamic = cfg.xbox_dynamic, .xbox_dynamic_paced = cfg.xbox_dynamic_paced});
    if (!owner.cataloged) printf("cannot construct machine: %s\n", error.message.c_str());
    return owner;
}

// ---- the run ---------------------------------------------------------------

// Comma-separated button list; "-"/"none"/empty = no buttons held.
std::vector<std::string> split_buttons(const std::string &s)
{
    std::vector<std::string> out;
    if (s == "-" || s == "none" || s.empty()) return out;
    std::string cur;
    for (char c : s) {
        if (c == ',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

void decode_button_spec(const std::string &spec,
                        std::vector<std::string> &ctrl, std::vector<std::string> &keys,
                        i32 &mdx, i32 &mdy, u32 &mbtn)
{
    ctrl.clear(); keys.clear(); mdx = 0; mdy = 0; mbtn = 0;
    if (spec.find('|') != std::string::npos) {
        std::vector<std::string> fields; std::stringstream fss(spec); std::string f;
        while (std::getline(fss, f, '|')) fields.push_back(f);
        if (fields.size() > 0 && fields[0] != "-") ctrl = split_buttons(fields[0]);
        if (fields.size() > 1 && fields[1] != "-") keys = split_buttons(fields[1]);
        if (fields.size() > 2 && fields[2] != "-") {
            std::vector<std::string> mv = split_buttons(fields[2]);
            if (mv.size() > 0) mdx = atoi(mv[0].c_str());
            if (mv.size() > 1) mdy = atoi(mv[1].c_str());
            if (mv.size() > 2) for (char c : mv[2]) { if (c == 'l') mbtn |= 1; if (c == 'r') mbtn |= 2; if (c == 'm') mbtn |= 4; }
        }
    } else {
        ctrl = split_buttons(spec);
    }
}

void apply_aux_inputs(const std::vector<physical_io_device *> &keyboards,
    const std::vector<physical_io_device *> &mice, const std::vector<physical_io_device *> &touchscreens,
    const run_config &cfg, u64 frame) {
    for (physical_io_device *pio : keyboards) {
        if (!pio) continue;
        JSM_KEYBOARD &keyboard = pio->keyboard;
        memset(keyboard.virtual_key_states, 0, sizeof(keyboard.virtual_key_states));
        keyboard.resolve_inputs();
    }
    for (const keyboard_window &window : cfg.keyboard_inputs) {
        if (frame < window.start || frame > window.end) continue;
        physical_io_device *pio = nullptr;
        for (physical_io_device *candidate : keyboards)
            if (candidate && candidate->connected && candidate->enabled) {
                pio = candidate;
                break;
            }
        if (!pio) continue;
        JSM_KEYBOARD &keyboard = pio->keyboard;
        for (const std::string &name : window.keys) {
            const JKEYS key = recorded_key_name_to_jkey(name);
            if (key == JK_NONE) continue;
            bool matched = false;
            for (u32 index = 0; index < keyboard.num_keys; ++index)
                if (keyboard.key_defs[index] == key) {
                    keyboard.virtual_key_states[index] = 1;
                    matched = true;
                    if (getenv("JOC_KBD_DEBUG"))
                        fprintf(stderr, "[kbd] frame %llu set '%s' jkey=%d at index %u\n",
                                static_cast<unsigned long long>(frame), name.c_str(), static_cast<i32>(key), index);
                    break;
                }
            if (!matched && getenv("JOC_KBD_DEBUG"))
                fprintf(stderr, "[kbd] frame %llu '%s' jkey=%d NOT FOUND in key_defs\n",
                        static_cast<unsigned long long>(frame), name.c_str(), static_cast<i32>(key));
        }
        keyboard.resolve_inputs();
    }

    for (physical_io_device *pio : mice)
        if (pio) {
            pio->mouse.buttons = 0;
            pio->mouse.abs.valid = false;
        }
    for (const mouse_window &window : cfg.mouse_inputs) {
        if (frame < window.start || frame > window.end) continue;
        for (physical_io_device *pio : mice) {
            if (!pio || !pio->connected || !pio->enabled) continue;
            if (window.absolute) {
                pio->mouse.abs.valid = window.absolute_valid;
                pio->mouse.abs.x = window.absolute_x;
                pio->mouse.abs.y = window.absolute_y;
                pio->mouse.abs.down = window.absolute_down;
            } else {
                pio->mouse.new_x += window.dx;
                pio->mouse.new_y += window.dy;
                pio->mouse.buttons |= window.buttons;
            }
        }
    }

    for (physical_io_device *pio : touchscreens)
        if (pio) pio->touchscreen.touch.down = 0;
    for (const touch_window &window : cfg.touches) {
        if (frame < window.start || frame > window.end) continue;
        physical_io_device *pio = nullptr;
        for (physical_io_device *candidate : touchscreens)
            if (candidate && candidate->connected && candidate->enabled) {
                pio = candidate;
                break;
            }
        if (!pio) continue;
        pio->touchscreen.touch.x = window.x;
        pio->touchscreen.touch.y = window.y;
        pio->touchscreen.touch.down = 1;
        break;
    }
}

// BIOS filenames a core needs, loaded from --bios <dir>. Empty list = no BIOS (most carts).
std::vector<firmware_file_description> bios_files(const run_config &cfg) {
    if (!cfg.has_construction_request) return {};
    const core_mode_description *mode = cfg.construction_request.mode;
    if (!mode || !mode->firmware) return {};
    std::vector<firmware_file_description> result;
    result.reserve(mode->firmware->files.size());
    for (const firmware_file_description &file : mode->firmware->files) {
        if (!configuration_dependencies_match(file.dependencies, cfg.construction_request.configuration)) continue;
        if (file.optional && (cfg.bios_dir.empty() ||
            !std::filesystem::exists(std::filesystem::path(cfg.bios_dir) / file.filename))) continue;
        result.push_back(file);
    }
    return result;
}

void apply_replay_rtc(jsm_system *sys, const run_config &cfg, u64 frame)
{
    for (const auto &change : cfg.option_schedule)
        if (change.frame == frame) {
            sys->option_changed(change.key.c_str(), change.value);
            printf("[option-at] frame %llu: %s=%d\n", static_cast<unsigned long long>(frame), change.key.c_str(), change.value);
        }
    if (cfg.rtc_schedule.empty()) return;
    const run_config::rtc_change *change = nullptr;
    for (auto &cp : cfg.rtc_schedule) { if (cp.frame <= frame) change = &cp; else break; }
    if (change && !sys->set_current_rtc_local(change->local)) sys->set_current_rtc_epoch(change->epoch);
}
} // namespace headless
