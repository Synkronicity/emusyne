#include "xbox_bus.h"
#include "helpers/hardware_catalog.h"
#include <cstdio>
#include <cstring>
#include <string>

namespace XBOX {
void core::sync_symphony_eeprom() {
    if (!smbus.eeprom.loaded) return;
    const u8 *const p = &smbus.eeprom.bytes[0x98];
    const u32 flags = static_cast<u32>(p[0]) |
                      (static_cast<u32>(p[1]) << 8) |
                      (static_cast<u32>(p[2]) << 16) |
                      (static_cast<u32>(p[3]) << 24);
    const bool surround_51 = ((flags & 0x00010000u) != 0u) || ((flags & 0x00000002u) != 0u);
    if (!before_first_frame() && use_symphony_apu) {
        apu_lock held(*this);
        auto cfg = symphony_apu.current_config();
        cfg.eeprom_surround_51 = surround_51;
        symphony_apu.apply_config(cfg);
    } else {
        auto cfg = symphony_apu.current_config();
        cfg.eeprom_surround_51 = surround_51;
        symphony_apu.apply_config(cfg);
    }
}

void core::option_changed(const char *key, i32 value) {
    if (std::string replacement(key); core_option_replace_deprecated(replacement, value, true, "a core option")) {
        option_changed(replacement.c_str(), value);
        return;
    }
    const auto update_symphony_cfg = [&](auto &&mutate) {
        if (!before_first_frame() && use_symphony_apu) {
            apu_lock held(*this);
            auto cfg = symphony_apu.current_config();
            mutate(cfg);
            symphony_apu.apply_config(cfg);
        } else {
            auto cfg = symphony_apu.current_config();
            mutate(cfg);
            symphony_apu.apply_config(cfg);
        }
    };
    if (!std::strcmp(key, "xbox_apu_backend") && value >= 0 && value <= 1 && before_first_frame()) {
        use_symphony_apu = (value == 1);
        if (use_symphony_apu) {
            stop_dsp_worker();
            apu.gp.observer = {};
            apu_host.surround = {};
            apu_host.thread.async.store(false, std::memory_order_relaxed);
            auto cfg = symphony_apu.current_config();
            cfg.dsp = dsp_off_request.load(std::memory_order_relaxed)
                          ? SYMPHONY::config::dsp_mode::hle
                          : SYMPHONY::config::dsp_mode::lle;
            symphony_apu.apply_config(cfg);
            sync_symphony_eeprom();
            symphony_apu.attach(this);
            symphony_apu.reset();
        } else if (audio_ring) {
            attach_surround_tap();
        }
    }
    if (!std::strcmp(key, "xbox_timing") && value >= 0 && value <= 2)
        timing_request.store(value, std::memory_order_release);
    if (!std::strcmp(key, "xbox_fast_sse")) sse_exact_request.store(value == 0, std::memory_order_release);
    if (!std::strcmp(key, "xbox_gpu_speed") && value >= 1 && value <= 8)
        gpu_speed.store(static_cast<u32>(value), std::memory_order_relaxed);
    if (!std::strcmp(key, "xbox_gpu_timing") && value >= 0 && value <= 3) {
        gpu_timing_option.store(static_cast<gpu_timing>(value), std::memory_order_relaxed);
        gpu_timing_changed.store(true, std::memory_order_release);
    }
    if (!std::strcmp(key, "xbox_cpu_cycles") && value >= 0 && value <= 1)
        cpu_cycles_request.store(value, std::memory_order_release);
    if (!std::strcmp(key, "xbox_dsp_emulation") && value >= 0 && value <= 1) {
        dsp_off_request.store(value == 0, std::memory_order_relaxed);
        if (before_first_frame()) dsps_off = value == 0;
        update_symphony_cfg([&](SYMPHONY::config &cfg) {
            cfg.dsp = value == 1 ? SYMPHONY::config::dsp_mode::lle : SYMPHONY::config::dsp_mode::hle;
        });
    }
    if (!std::strcmp(key, "xbox_symphony_endpoint") && value >= 0 && value <= 1) {
        update_symphony_cfg([&](SYMPHONY::config &cfg) {
            cfg.endpoint = value == 1 ? SYMPHONY::config::endpoint_mode::speakers
                                      : SYMPHONY::config::endpoint_mode::headphones;
        });
    }
    if (!std::strcmp(key, "xbox_symphony_legacy") && value >= 0 && value <= 1) {
        update_symphony_cfg([&](SYMPHONY::config &cfg) {
            cfg.legacy = value == 1 ? SYMPHONY::config::legacy_mode::pro_logic_ii
                                    : SYMPHONY::config::legacy_mode::none;
        });
    }
    if (!std::strcmp(key, "xbox_hle_room") && value >= 0 && value <= 100) {
        update_symphony_cfg([&](SYMPHONY::config &cfg) {
            cfg.hle_room_size = static_cast<f32>(value) / 100.0f;
        });
    }
    if (!std::strcmp(key, "xbox_hle_damping") && value >= 0 && value <= 100) {
        update_symphony_cfg([&](SYMPHONY::config &cfg) {
            cfg.hle_damping = static_cast<f32>(value) / 100.0f;
        });
    }
    if (!std::strcmp(key, "xbox_hle_wet") && value >= 0 && value <= 100) {
        update_symphony_cfg([&](SYMPHONY::config &cfg) {
            cfg.hle_wet_level = static_cast<f32>(value) / 100.0f;
        });
    }
    if (!std::strcmp(key, "xbox_network") && value >= 0 && value <= 2)
        network_request.store(value, std::memory_order_release);
    if (!std::strcmp(key, "xbox_drive_timing") && value >= 0 && value <= 2) {
        drive_timing_option = static_cast<drive_timing>(value);
        drive_timing_mode = title_drive_timing >= 0 ? static_cast<drive_timing>(title_drive_timing) : drive_timing_option;
    }
    if (!std::strcmp(key, "xbox_cpu") && value >= 0 && value <= 1 && before_first_frame()) {
        auto execution = cpu.execution_configuration();
        if (execution.native != (value == 0)) {
            execution.native = value == 0;
            cpu.configure_execution(execution);
        }
    }
    static constexpr struct { const char *key; i32 console_settings::*field; i32 last; } settings[] = {
        {"xbox_video_mode", &console_settings::video_mode, 4},
        {"xbox_hd_modes", &console_settings::hd_modes, 4},
        {"xbox_audio_mode", &console_settings::audio_mode, 3},
        {"xbox_digital_audio", &console_settings::digital_audio, 3},
        {"xbox_time_zone", &console_settings::time_zone, 1},
        {"xbox_region", &console_settings::region, 4}};
    bool console_setting = false;
    for (const auto &setting : settings)
        if (!std::strcmp(key, setting.key) && value >= 0 && value <= setting.last) {
            console_options.*setting.field = value;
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
    const bool changed = apply_console_settings(smbus.eeprom.bytes, settings, host_zone_known ? &host_zone : nullptr);
    sync_symphony_eeprom();
    if (!changed) return;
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
