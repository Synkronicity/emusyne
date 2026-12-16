#include "xbox_bus.h"
#include "helpers/hardware_catalog.h"
#include "helpers/work_pool.h"
#include <cstdio>
#include <cstring>
#include <iterator>
#include <tuple>
#include <string>

namespace XBOX {
namespace {
// The dashboard's console settings an option sets, and the value that leaves each as the dashboard set it.
constexpr struct { const char *key; i32 console_settings::*field; i32 last, dashboards; } console_keys[] = {
    {"xbox_video_mode", &console_settings::video_mode, 4, 0},
    {"xbox_hd_modes", &console_settings::hd_modes, 4, 0},
    {"xbox_audio_mode", &console_settings::audio_mode, 3, 0},
    {"xbox_digital_audio", &console_settings::digital_audio, 3, 0},
    {"xbox_time_zone", &console_settings::time_zone, 1, 0},
    {"xbox_region", &console_settings::region, 4, 0},
    {"xbox_pal60", &console_settings::pal60, 2, 2},
    {"xbox_language", &console_settings::language, 9, 0}};
static_assert(std::size(console_keys) == std::tuple_size_v<decltype(core::launch_only_settings)>);
}

void core::option_for_launch(const char *key, i32 value) {
    for (size_t i = 0; i < std::size(console_keys); ++i)
        if (!std::strcmp(key, console_keys[i].key) && value >= 0 && value <= console_keys[i].last) launch_only_settings[i] = value;
}

void core::option_changed(const char *key, i32 value) {
    if (std::string replacement(key); core_option_replace_deprecated(replacement, value, true, "a core option")) {
        option_changed(replacement.c_str(), value);
        return;
    }
    if (!std::strcmp(key, "xbox_timing") && value >= 0 && value <= 2)
        timing_request.store(value, std::memory_order_release);
    if (!std::strcmp(key, "xbox_fast_sse")) sse_exact_request.store(value == 0, std::memory_order_release);
    if (!std::strcmp(key, "xbox_gpu_speed") && value >= 1 && value <= 8)
        gpu_speed.store(static_cast<u32>(value), std::memory_order_relaxed);
    // No setting offers the GPU's timing: tests and recordings name it by its number.
    if (!std::strcmp(key, "xbox_gpu_timing") && value >= 0 && value <= 3) {
        gpu_timing_option.store(static_cast<gpu_timing>(value), std::memory_order_relaxed);
        gpu_timing_changed.store(true, std::memory_order_release);
    }
    if (!std::strcmp(key, "xbox_cpu_cycles") && value >= 0 && value <= 1)
        cpu_cycles_request.store(value, std::memory_order_release);
    if (!std::strcmp(key, "xbox_dsp_emulation") && value >= -1 && value <= 2) {
        // -1 Automatic: On, or Symphony with two cores or fewer (the frontend sends its own choice).
        if (value == -1) value = WorkPool::physical_cores() <= 2 ? 2 : 1;
        const bool off = value != 1;
        symphony_reverb.store(value == 2, std::memory_order_relaxed);
        dsp_off_request.store(off, std::memory_order_relaxed);
        if (before_first_frame()) dsps_off = off;
    }
    if (!std::strcmp(key, "xbox_network") && value >= 0 && value <= 2)
        network_request.store(value, std::memory_order_release);
    if (!std::strcmp(key, "xbox_drive_timing") && value >= 0 && value <= 2) {
        drive_timing_option = static_cast<drive_timing>(value);
        drive_timing_mode = title_drive_timing >= 0 ? static_cast<drive_timing>(title_drive_timing) : drive_timing_option;
    }
    // No setting offers the interpreter: games always run on the recompiler; tests name the CPU by its number.
    if (!std::strcmp(key, "xbox_cpu") && value >= 0 && value <= 1 && before_first_frame()) {
        auto execution = cpu.execution_configuration();
        if (execution.native != (value == 0)) {
            execution.native = value == 0;
            cpu.configure_execution(execution);
        }
    }
    bool console_setting = false;
    for (size_t i = 0; i < std::size(console_keys); ++i)
        if (!std::strcmp(key, console_keys[i].key) && value >= 0 && value <= console_keys[i].last) {
            // Changed again during the launch: the user's own choice, kept like any other.
            if (launch_only_settings[i] >= 0 && launch_only_settings[i] != value) launch_only_settings[i] = -1;
            console_options.*console_keys[i].field = value;
            console_setting = true;
        }
    if (!std::strcmp(key, "xbox_av_pack") && value >= 0 && value <= 2) {
        static constexpr u8 packs[3]{6, 4, 1};
        av_pack = packs[value];
        console_setting = true;
    }
    if (console_setting && before_first_frame()) {
        smbus.smc.av_pins = av_pack;
        apply_console_options();
    }
}

void core::apply_console_options() {
    // The kernel's clock-valid pattern, 55h AAh over CMOS 10h-6Fh and 80h-FFh as the kernel writes it
    // when the dashboard sets the clock; without it the dashboard asks for the time. The century
    // (7Fh), which the kernel reads with the year.
    if (console_options.time_zone == 1 && rtc.chip.ram && rtc.chip.ram_size >= 256) {
        for (u32 at = 0x10; at < 0x100; ++at)
            if (at < 0x70 || at >= 0x80) rtc.chip.ram[at] = at & 1 ? 0xaa : 0x55;
        if (!rtc.chip.ram[0x7f]) rtc.chip.ram[0x7f] = rtc.chip.encode(20);
    }
    console_settings settings = console_options;
    if (settings.video_mode == 4) settings.video_mode = disc_widescreen.load(std::memory_order_relaxed) ? 3 : 1;
    // The first the disc's title allows: North America, Japan, then Europe.
    if (settings.region == 4) {
        const u32 allowed = disc_regions.load(std::memory_order_relaxed);
        settings.region = allowed & 1 ? 1 : allowed & 2 ? 2 : allowed & 4                               ? 3 : 0;
    }
    if (!smbus.eeprom.loaded) return;
    const host_time_zone *zone = host_zone_known ? &host_zone : nullptr;
    // The settings given for this launch alone are applied over the EEPROM as it is without them: last time's
    // launch-only bytes the guest has not written since go back first, then the kept settings, then the launch's.
    auto &bytes = smbus.eeprom.bytes;
    std::array<u8, 256> kept = bytes;
    for (size_t at = 0; at < kept.size(); ++at)
        if (eeprom_launch_byte[at] && !smbus.eeprom.written[at] && kept[at] == eeprom_launched[at]) kept[at] = eeprom_kept[at];
    console_settings kept_settings = settings;
    for (size_t i = 0; i < std::size(console_keys); ++i)
        if (launch_only_settings[i] >= 0) kept_settings.*console_keys[i].field = console_keys[i].dashboards;
    apply_console_settings(kept, kept_settings, zone);
    std::array<u8, 256> live = kept;
    apply_console_settings(live, settings, zone);
    // The protected section (00h-2Fh) is sealed as a whole: its launch bytes go back together or not at all.
    const bool sealed_changed = !std::equal(kept.begin(), kept.begin() + 0x30, live.begin());
    for (size_t at = 0; at < live.size(); ++at) eeprom_launch_byte[at] = live[at] != kept[at] || (at < 0x30 && sealed_changed);
    eeprom_kept = kept;
    eeprom_launched = live;
    smbus.eeprom.written.fill(false);
    if (live == bytes) return;
    bytes = live;
    smbus.eeprom.dirty = true;
    publish_eeprom();
}

void core::apply_x87_precision_request() {
    const i32 request = x87_precision_request.exchange(-1, std::memory_order_acq_rel);
    if (request < 0 || cpu.fpu.native_precision == request) return;
    cpu.set_x87_native_precision(static_cast<u8>(request));
    std::fprintf(stderr, "[xbox] x87 now %s (frame %llu)\n",
                 request == X87::core::NATIVE_MIXED ? "at the control word's precision" : "forced FP32",
                 static_cast<unsigned long long>(frames));
}

void core::apply_cpu_cycles_request() {
    const i32 request = cpu_cycles_request.exchange(-1, std::memory_order_acq_rel);
    if (request < 0 || dynamic.count_cycles == (request != 0)) return;
    dynamic.count_cycles = request != 0;
    cpu.set_dynamic_count_cycles(dynamic.count_cycles);
    if (dynamic.enabled && !dynamic.paced)
        std::fprintf(stderr, "[xbox-clock] uncapped: the CPU's cycles %s (frame %llu)\n",
                     dynamic.count_cycles ? "counted" : "not counted, its time instead",
                     static_cast<unsigned long long>(frames));
}

void core::apply_gpu_timing_change() {
    if (gpu_timing_changed.exchange(false, std::memory_order_acq_rel)) apply_fence_policy();
}

void core::apply_sse_exact_request() {
    const i32 request = sse_exact_request.exchange(-1, std::memory_order_acq_rel);
    if (request < 0 || !cpu.set_sse_exact_flags(request != 0)) return;
    std::fprintf(stderr, "[xbox] SSE status flags now %s (frame %llu)\n", request ? "exact" : "fast",
                 static_cast<unsigned long long>(frames));
}
}
