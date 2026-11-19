#include "xbox.h"
#include "apu/dsp_jit.h"
#include "component/timing/dynamic_switch.h"
#include "helpers/hardware_catalog.h"
#include "helpers/machine_nvram.h"
#include "component/cpu/x86/host_mmu/cpu.h"
#include "component/cpu/x86/native/para/para_execution.h"
#include "helpers/ram_write_log.h"
#include "helpers/stall_watch.h"
#include "helpers/work_pool.h"
#include "helpers/test_env.h"
#include <algorithm>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace XBOX {
#if XBOX_BOOT_DIAG
void boot_capture::append(boot_event event) {
    if (size) {
        auto &last = events[(dropped + size - 1) % capacity];
        if (event.kind == event_kind::io_read && last.kind == event.kind &&
            last.cs == event.cs && last.eip == event.eip &&
            last.address == event.address && last.width == event.width && last.value == event.value) {
            ++last.repeats;
            return;
        }
    }
    if (size == capacity) { events[dropped++ % capacity] = event; return; }
    events[size++] = event;
}
void boot_capture::transmit(u8 byte) {
    if (serial_size == serial.size()) ++serial_dropped;
    else serial[serial_size++] = byte;
}
void core::record(event_kind kind, u32 address, u32 value, u8 width) {
    capture.append({.cycle = cpu.diagnostic_instruction_ticks(), .eip = kind == event_kind::reset ? cpu.regs.EIP : cpu.diagnostic_instruction_eip(),
        .address = address, .value = value, .cs = cpu.regs.CS, .width = width, .kind = kind});
}
void core::checkpoint(u32 id) {
    capture.append({.cycle = cpu.cpu_clock(), .eip = cpu.regs.EIP,
        .address = id, .cs = cpu.regs.CS, .kind = event_kind::checkpoint});
}
#endif

core::core(const system_config &config) : ram(ram_size),
    serial_enabled(config.xbox_debug_serial) {
    kind = jsm::systems::XBOX;
    std::snprintf(label, sizeof label, "Xbox");
    has.load_BIOS = true; has.set_audio_ring = true;
    dsp_frame_start = choose_dsp_frame_start();
    g_work_pool.reserve_threads(3 + (apu_gets_thread(false) ? 1 : 0));
    {
        const std::time_t now = std::time(nullptr);
        std::tm civil{};
#if defined(_WIN32)
        gmtime_s(&civil, &now);
#else
        gmtime_r(&now, &civil);
#endif
        host_zone_known = query_host_time_zone(civil.tm_year + 1900, host_zone);
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (const char *text = test_env("XBOX_LOCKSTEP"); text && *text && std::strcmp(text, "0"))
        lockstep = 1;
#endif
    cpu.dynamic_count_cycles = dynamic.count_cycles;
    if (config.xbox_dynamic && !lockstep) {
        dynamic.enabled = true;
        dynamic.paced = config.xbox_dynamic_paced;
        cpu.dynamic_timing = true;
        cpu.dynamic_paced = dynamic.paced;
        if (const char *v = test_env("XBOX_DYNAMIC_IN_PLACE")) dynamic.in_place = std::strcmp(v, "0") != 0;
        if (console_diagnostics)
            std::fprintf(stderr, "[xbox-clock] dynamic real-time timing, %s: nominal 733 MHz\n",
                         dynamic.paced ? "paced" : "uncapped");
    }
    if (const char *v = std::getenv("XBOX_EVENT_CENSUS")) event_census.on = std::strcmp(v, "0") != 0;
    forced_fences = config.xbox_honest_fences ? 1 : config.xbox_run_ahead_fences ? 2 : 0;
    honest_fences = forced_fences == 1 ||
                    (forced_fences == 0 && config.xbox_dynamic && !config.xbox_dynamic_paced);
    gpu.hand_over_by_progress = dynamic.enabled;
    APU::DSP::JIT::configure(apu.gp, "GP");
    APU::DSP::JIT::configure(apu.ep, "EP");
    apu.ep.skip_ac3_encoder = true;
    cpu.instruction_tick_scale = 100 + std::clamp(config.xbox_memory_overhead_percent, 0, 100);
    cpu.timestamp_tick_divisor = 100;
    cpu.xbox_cpuid = true;
    cpu.wait_loops_idle = true;
    // Its kernel and games run at CPL 0.
    cpu.region_supervisor_memory = true;
    jsm::stall::configure();
    if (const char *path = std::getenv("XBOX_FRAME_STATS"); path && *path && !open_frame_stats(path))
        std::fprintf(stderr, "[xbox-frames] cannot write %s\n", path);
    // The Xbox's first megabyte is all RAM: no PC adapter/BIOS/VGA hole.
    cpu.set_fast_ram_hole(0, 0);
    cpu.apic_present = true;
    cpu.apic_base_changed = [](void *p, u32) {
        auto &b = *static_cast<core *>(p);
        // The reset APIC page is outside RAM.
        if (b.cpu.apic_base.enabled() && (b.cpu.apic_base.value & 0xfffff000) != 0xfee00000)
            b.fail(access_kind::cpu_config, 0x1b, b.cpu.apic_base.value, 8);
    };
    cpu.guest_exception = [](void *p, u8 vector, i32 err, u32 eip, u32 cr2) {
        auto &g = static_cast<core *>(p)->guest_exceptions;
        if (vector == 7) { ++g.lazy_x87; return; }
        if (g.count < g.notes.size()) g.notes[g.count] = {static_cast<core *>(p)->frames, eip, cr2, err, vector};
        ++g.count;
    };
    if (!cpu.configure_cached_block_clock(cpu_tick_hz)) std::abort();
    // Its kernel boots on a limited CS.
    auto execution = config.pc_execution;
    X86::apply_para_execution(execution, true, true);
    // The Xbox runs only at ring 0, and its code segment is zero-based with a 0xBFFFFFFF limit.
    execution.kernel_hot_view = true;
    execution.cs_limit_pin = true;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (lockstep) {
        auto &diagnostics = execution.native_diagnostics;
        diagnostics.para_check = true;
        if (const char *after = test_env("XBOX_LOCKSTEP_AFTER"))
            diagnostics.para_check_after = std::strtoull(after, nullptr, 10);
        std::fprintf(stderr, "[xbox] lockstep: each para block's first run checked against the interpreter, from "
                     "CPU cycle %llu; LLE timing\n", static_cast<unsigned long long>(diagnostics.para_check_after));
    }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    if (const char *map = std::getenv("XBOX_NATIVE_MAP"); map && *map)
        execution.profiles.native_map_path = map;
#endif
#if defined(__aarch64__)
    if (execution.native && execution.asynchronous && !execution.para &&
        execution.hot_threshold == X86::execution_config{}.hot_threshold) {
        execution.tiered_compilation = true;
        execution.hot_threshold = 64;
    }
#endif
#if defined(EMUSYNE_X64_PARA)
    if (execution.para) cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
#endif
    cpu.set_x87_note_publication(X87::core::NOTE_NONE);
    cpu.set_x87_native_precision(X87::core::NATIVE_FP32);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (const char *text = std::getenv("XBOX_COMPILE_DIAG")) {
        X86::cfg_diagnostic::config diagnostics;
        std::string list(text);
        if (const size_t colon = list.find(':'); colon != std::string::npos) {
            const std::string detail = list.substr(colon + 1);
            diagnostics.output = detail == "machine" ? X86::cfg_diagnostic::detail::machine
                : detail == "mir"                    ? X86::cfg_diagnostic::detail::mir : X86::cfg_diagnostic::detail::cells;
            list.resize(colon);
        }
        for (size_t at = 0; at < list.size();) {
            const size_t comma = std::min(list.find(',', at), list.size());
            diagnostics.pcs.push_back(static_cast<u32>(std::strtoul(list.substr(at, comma - at).c_str(), nullptr, 16)));
            at = comma + 1;
        }
        cpu.configure_compile_diagnostics(diagnostics);
    }
#endif
    cpu.configure_execution(execution);
    rtc.reset(); rtc.ram[6] = 7; rtc.ram[7] = rtc.ram[8] = 1; // 2000-01-01, Saturday
    // USB0 has four root ports and USB1 two; a frame is a millisecond.
    usb[1].port_count = 2;
    for (auto &host : usb) host.frame_ticks = timing_hz / 1000;
    usb[0].attach(0, &internal_hub);
    constexpr u8 front_ports[4]{3, 4, 1, 2};
    for (u8 n = 0; n < controller_ports.size(); ++n) controller_ports[n] = {this, front_ports[n]};
    const char *irq_names[]{"GPU", "USB0", "USB1", "NIC", "APU", "ACI", "IDE", "SCI", "SMBus"};
    for (auto &pin : irq_pins) pin.mux.setup_irq(0, "direct", IRQMBK_flipflop);
    for (u8 n = 0; n < static_cast<u8>(irq_source::count); ++n) {
        device_irqs.setup_irq(n, irq_names[n], IRQMBK_flipflop);
        for (auto &pin : irq_pins) pin.mux.setup_irq(n + 1, irq_names[n], IRQMBK_flipflop);
    }
    cpu.bus_ptr = this;
    cpu.set_pending_ram(&pending_cpu_begin, &pending_cpu_end, &pending_cpu_pages);
    if (const char *v = std::getenv("XBOX_SETTLE_CENSUS")) settle_census.enabled = std::strcmp(v, "0") != 0;
    if (const char *v = std::getenv("XBOX_EIP_CENSUS"); v && std::strcmp(v, "0") != 0) {
        eip_census.enabled = true;
        eip_census.from_frame = std::strtoull(v, nullptr, 10);
        eip_census.table.assign(static_cast<size_t>(1) << 16, {0, 0});
    }
    cpu.resolve_physical_context = this;
    cpu.resolve_physical = [](void *p, u32 address) {
        return static_cast<core *>(p)->ram_backing_address(address);
    };
    cpu.intr_ack = [](void *p) { return static_cast<core *>(p)->acknowledge_irq(); };
    cpu.interrupt_boundary = [](void *p) { static_cast<core *>(p)->interrupt_boundary(); };
    cpu.bus_access[0] = {
        .read8 = [](void *p, u32 a) -> u8 { return static_cast<core *>(p)->read_memory(a, 1); },
        .read16 = [](void *p, u32 a) -> u16 { return static_cast<core *>(p)->read_memory(a, 2); },
        .read32 = [](void *p, u32 a) -> u32 { return static_cast<core *>(p)->read_memory(a, 4); },
        .write8 = [](void *p, u32 a, u8 v) { static_cast<core *>(p)->write_memory(a, v, 1); },
        .write16 = [](void *p, u32 a, u16 v) { static_cast<core *>(p)->write_memory(a, v, 2); },
        .write32 = [](void *p, u32 a, u32 v) { static_cast<core *>(p)->write_memory(a, v, 4); },
        .in8 = [](void *p, u16 a) -> u8 { return static_cast<core *>(p)->read_io(a, 1); },
        .in16 = [](void *p, u16 a) -> u16 { return static_cast<core *>(p)->read_io(a, 2); },
        .in32 = [](void *p, u16 a) -> u32 { return static_cast<core *>(p)->read_io(a, 4); },
        .out8 = [](void *p, u16 a, u8 v) { static_cast<core *>(p)->write_io(a, v, 1); },
        .out16 = [](void *p, u16 a, u16 v) { static_cast<core *>(p)->write_io(a, v, 2); },
        .out32 = [](void *p, u16 a, u32 v) { static_cast<core *>(p)->write_io(a, v, 4); },
    };
    cpu.select_bus_access<false>();
#if XBOX_BOOT_DIAG
    uart.tx_ctx = this;
    uart.tx_byte = [](void *p, u8 value) {
        auto &board = *static_cast<core *>(p);
        board.capture.transmit(value);
        board.record(event_kind::serial, 0, value, 1);
    };
#endif
    bind_gpu_port();
    reset();
}

core::~core() {
    if (dynamic.host.release) dynamic.host.release(this);
    stop_apu_thread();
    release_machine_nvram();
    report_settle_census();
    report_dsp_census();
    if (std::getenv("PC_CODE_WRITE_CENSUS")) cpu.print_code_write_census(0);
    if (console_diagnostics) print_dynamic_census();
    print_frame_stats();
    if (console_diagnostics) { extern void park_lead_print(f64); park_lead_print(static_cast<f64>(dynamic.host.counter_hz)); } // TEMP
    open_frame_stats(nullptr);
    if (!shared_ram) return;
    if (host_ram) jsm::g_ram_write_log.detach();
    host_ram = nullptr;
    X86::host_mmu::teardown();
    cpu.host_mmu_flush = nullptr;
    cpu.host_mmu_flush_all = nullptr;
    cpu.host_mmu_invalidate = nullptr;
    cpu.host_mmu_invalidate_page = nullptr;
    cpu.host_mmu_internal_write = nullptr;
    cpu.host_mmu_code_page = nullptr;
    cpu.host_mmu_track_page_table = nullptr;
    cpu.host_mmu_map = nullptr;
    cpu.host_mmu_table_refs = nullptr;
    cpu.host_mmu_fetch_a = nullptr;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    cpu.host_dispatch_publish = nullptr;
    cpu.host_dispatch_invalidate = nullptr;
    cpu.host_dispatch_code_write = nullptr;
    cpu.host_dispatch_invalidate_bank = nullptr;
    cpu.host_dispatch_invalidate_all = nullptr;
    cpu.host_dispatch_reset = nullptr;
#endif
}
static X86::host_mmu::memory_layout alias_layout(core &b) {
    X86::host_mmu::memory_layout layout{static_cast<u32>(b.ram_size)};
    layout.settle_context = &b;
    layout.settle_pending = [](void *context, u32 physical, u32 bytes, bool write) {
        return static_cast<core *>(context)->settle_pending_ram(physical, bytes, write);
    };
    layout.pending = [](void *context, u32 physical, bool write) {
        const auto &b = *static_cast<core *>(context);
        return write ? b.cpu.pending_ram(physical & ~0xFFFu, 0x1000u) : b.pending_read(physical & ~0xFFFu, 0x1000u);
    };
    return layout;
}

bool core::install_aperture() {
    if (shared_ram) return true;
    namespace fm = X86::host_mmu;
    auto client = fm::bind_cpu(cpu);
    client.board = this;
    client.ram_bytes = ram_size;
    client.fault = [](void *p, u32 linear, bool write, const u64 *gprs, u64 pc,
                      const u64 *simd, u64 *resume, bool overrun,
                      const u64 *host_flags, const void *host_fxsave) {
        auto &b = *static_cast<core *>(p);
        return fm::repair_fault(b.cpu, alias_layout(b), linear, write,
                                gprs, pc, simd, resume, overrun, host_flags, host_fxsave);
    };
    u8 *read{}, *write{};
    u32 *physical{};
#if defined(PC_PARA_VIEWS)
    X86::host_zero_base = X86::host_zero_base_available;
    cpu.host_mmu_para_zero = X86::host_zero_base;
    cpu.host_mmu_reproject = [](void *) { fm::zero_reproject(); };
    if (X86::host_zero_base && console_diagnostics)
        std::fprintf(stderr, "[xbox] para's view of guest memory at address 0: its operands are the guest's own "
                             "(PARA_ZERO=0: not)\n");
#endif
    if (!fm::setup(client, ram.data(), ram_size, &shared_ram, &read, &write, &physical)) return false;
#if defined(PC_PARA_VIEWS)
    cpu.host_mmu_set_windows(read, write, u64{1} << 32);
#else
    cpu.host_mmu_window = read;
    cpu.host_mmu_write_window = write;
#endif
    cpu.host_mmu_write_load_proves_write = write != read;
    cpu.host_mmu_physical_page = physical;
    cpu.host_mmu_mapping_flags = fm::mapping_flags();
    cpu.host_mmu_pte_address = fm::pte_addresses();
    cpu.host_mmu_permissions = fm::translation_permissions();
    cpu.host_mmu_table_refs = fm::page_table_refs();
    cpu.host_mmu_fetch_a = fm::fetch_a_pages();
    cpu.host_mmu_flush = [](void *) { fm::flush(); };
    cpu.host_mmu_flush_all = [](void *) { fm::flush_all(); };
    cpu.host_mmu_invalidate = [](void *, u32 linear) { fm::invalidate(linear); };
    cpu.host_mmu_invalidate_page = [](void *, u32 linear, u32 directory) { return fm::invalidate_page(linear, directory); };
    cpu.host_mmu_internal_write = [](void *, u32 physical, bool before) { fm::prepare_internal_write(physical, before); };
    cpu.host_mmu_code_page = [](void *, u32 physical) { fm::protect_code_page(physical); };
    cpu.host_mmu_track_page_table = [](void *, u32 physical, u32 code) { return fm::watch_fetch_a_page(physical, code); };
    cpu.host_mmu_map = [](void *p, u32 linear, u32 physical, bool write) {
        auto &b = *static_cast<core *>(p);
        return fm::prepare_alias(b.cpu, alias_layout(b), linear, physical, write);
    };
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    cpu.host_dispatch_publish = [](void *, u8 bank, u32 linear, u32 physical,
        void *entry, void *fallback, void *validation, u32 span, u32 *version, u8 *rearm,
        const X86::host_dispatch_source_span *sources, u32 count,
        X86::host_dispatch_validation_chain *validations) {
        return fm::host_dispatch_publish_sources(bank, linear, physical, entry, fallback,
            validation, span, version, rearm, sources, count, validations);
    };
    cpu.host_dispatch_invalidate = [](void *, u32 page) { fm::host_dispatch_invalidate(page); };
    cpu.host_dispatch_code_write = [](void *, u32 physical, u32 size, u32 version, u8 phase) {
        fm::host_dispatch_code_write(physical, size, version, phase);
    };
    cpu.host_dispatch_invalidate_bank = [](void *, u8 bank) { return fm::host_dispatch_invalidate_bank(bank); };
    cpu.host_dispatch_invalidate_all = [](void *) { fm::host_dispatch_invalidate_all(); };
    cpu.host_dispatch_reset = [](void *) { fm::host_dispatch_reset(); };
#endif
    ram.clear();
    ram.shrink_to_fit();
    cpu.set_fast_ram(shared_ram, ram_size);
    host_ram = fm::host_view();
    if (host_ram && !jsm::g_ram_write_log.active()) {
        const char *setting = test_env("EMUSYNE_RAM_WRITE_LOG");
        if (setting && std::atoi(setting) == 0) host_ram = nullptr;
        else {
            jsm::g_ram_write_log.attach(shared_ram, ram_size,
                {nullptr,
                 [](void *, uint64_t *bits, size_t pages, bool *all) {
                     *all = fm::write_log_take_foreign();
                     return fm::write_log_fetch(bits, pages);
                 },
                 [](void *, const uint64_t *bits, size_t pages) { return fm::write_log_reprotect(bits, pages); }});
            if (console_diagnostics)
                std::fprintf(stderr, "[xbox] RAM write log on: %u MB, the CPU's stores caught by page protection\n",
                             static_cast<u32>(ram_size >> 20));
        }
    } else host_ram = nullptr;
    cpu.invalidate_stack_cache();
    cpu.native_mask_refresh();
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    cpu.native_host_dispatch_backend_ready();
#endif
    return true;
}

bool core::load_firmware(std::span<const u8> bios, std::span<const u8> boot) {
    // Real flash capacities.
    if ((bios.size() != 256 * 1024 && bios.size() != 512 * 1024 && bios.size() != 1024 * 1024) ||
        boot.size() != mcpx.size()) { firmware_ready = false; return false; }
    flash.assign(bios.begin(), bios.end());
    std::copy(boot.begin(), boot.end(), mcpx.begin());
    firmware_ready = true;
    reset();
    return true;
}
void core::load_BIOS(multi_file_set &files) {
    apu.ep.encoder_rom.reset();
    apu.ep.y_rom_image.reset();
    apu.ep.y_rom = {};
    apu.ep.reset();
    std::span<const u8> bios, boot, console, encoder;
    bool console_supplied = false, encoder_supplied = false;
    for (auto &file : files.files) {
        const auto bytes = std::span(static_cast<const u8 *>(file.buf.ptr), file.buf.size);
        if (!std::strcmp(file.name, "mcpx_1.0.bin")) boot = bytes;
        else if (!std::strcmp(file.name, "Complex_4627.bin")) bios = bytes;
        else if (!std::strcmp(file.name, "eeprom.bin")) { console = bytes; console_supplied = true; }
        else if (!std::strcmp(file.name, "dolby_ep.bin")) { encoder = bytes; encoder_supplied = true; }
    }
    eeprom = {};
    eeprom_from_file = console_supplied;
    if (console_supplied && !eeprom.load(console)) { firmware_ready = false; return; }
    if (!console_supplied) {
        const auto made = default_eeprom();
        eeprom.load(made);
    }
    bind_machine_nvram();
    if (encoder_supplied && !apu.ep.load_encoder_rom(encoder)) { firmware_ready = false; return; }
    // The EP's Y ROM: the Dolby Digital encoder's tables, from ATSC A/52.
    apu.ep.load_computed_y_rom();
    load_firmware(bios, boot);
}
void core::bind_machine_nvram() {
    u8 *record = nvram_record;
    if (!record) return;
    u8 *slot = machine_nvram::bytes(record);
    const u64 stored = machine_nvram::stored(record);
    if (stored >= nvram_cmos) eeprom.load({slot + nvram_eeprom, eeprom.bytes.size()});
    else if (!eeprom.loaded) return;
    if (stored < nvram_bytes) {
        std::array<u8, nvram_bytes> bytes{};
        std::copy(eeprom.bytes.begin(), eeprom.bytes.end(), bytes.begin() + nvram_eeprom);
        std::copy(rtc.ram, rtc.ram + sizeof rtc.ram_internal, bytes.begin() + nvram_cmos);
        machine_nvram::store(record, bytes);
        std::fprintf(stderr, "Xbox machine: its EEPROM and CMOS are kept beside its disk from now on, starting from %s\n",
                     stored ? "the EEPROM it kept" : eeprom_from_file ? "the firmware folder's eeprom.bin"
                                                                     : "a generated EEPROM (no eeprom.bin)");
    }
    rtc.ram = slot + nvram_cmos; rtc.ram_size = sizeof rtc.ram_internal;
}
void core::release_machine_nvram() {
    publish_eeprom();
    if (rtc.ram != rtc.ram_internal) {
        std::memcpy(rtc.ram_internal, rtc.ram, sizeof rtc.ram_internal);
        rtc.ram = rtc.ram_internal;
    }
    nvram_record = nullptr;
}
void core::publish_eeprom() {
    if (!eeprom.dirty) return;
    if (nvram_record && machine_nvram::stored(nvram_record) >= nvram_cmos)
        std::memcpy(machine_nvram::bytes(nvram_record) + nvram_eeprom, eeprom.bytes.data(), eeprom.bytes.size());
    eeprom.dirty = false;
}
namespace {
i64 days_from_civil(i64 year, u32 month, u32 day) {
    year -= month <= 2;
    const i64 era = (year >= 0 ? year : year - 399) / 400;
    const i64 m = month, yoe = year - era * 400, doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + day - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}
rtc_datetime civil_from_seconds(i64 seconds) {
    const i64 days = (seconds >= 0 ? seconds : seconds - 86399) / 86400, of_day = seconds - days * 86400;
    const i64 z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
    const i64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    const i64 month = mp < 10 ? mp + 3 : mp - 9;
    rtc_datetime out{};
    out.year = static_cast<u16>(yoe + era * 400 + (month <= 2)); out.month = static_cast<u8>(month);
    out.day = static_cast<u8>(doy - (153 * mp + 2) / 5 + 1);
    out.hour = static_cast<u8>(of_day / 3600); out.minute = static_cast<u8>(of_day / 60 % 60); out.second = static_cast<u8>(of_day % 60);
    out.weekday = static_cast<u8>(((days % 7) + 11) % 7); // 1970-01-01 was a Thursday (4)
    return out;
}
i64 seconds_from_civil(const rtc_datetime &t) {
    return days_from_civil(t.year, t.month, t.day) * 86400 + t.hour * 3600 + t.minute * 60 + t.second;
}
}
i64 core::rtc_utc() const {
    // The kernel keeps 2000-2099 in the two-digit year.
    rtc_datetime t{};
    t.year = static_cast<u16>(2000 + rtc.decode(rtc.ram[9])); t.month = rtc.decode(rtc.ram[8]); t.day = rtc.decode(rtc.ram[7]);
    t.hour = rtc.hour(); t.minute = rtc.decode(rtc.ram[2]); t.second = rtc.decode(rtc.ram[0]);
    if (t.month < 1 || t.month > 12 || t.day < 1 || t.day > 31 || t.hour > 23 || t.minute > 59 || t.second > 59) return -1;
    return seconds_from_civil(t);
}
void core::set_rtc_utc(i64 seconds) {
    const rtc_datetime t = civil_from_seconds(seconds);
    if (t.year < 2000 || t.year > 2099) return;
    rtc.ram[0] = rtc.encode(t.second); rtc.ram[2] = rtc.encode(t.minute); rtc.set_hour(t.hour);
    rtc.ram[6] = rtc.encode(t.weekday); // 0 is Sunday: what the kernel itself writes
    rtc.ram[7] = rtc.encode(t.day); rtc.ram[8] = rtc.encode(t.month); rtc.ram[9] = rtc.encode(t.year % 100);
    // The century in 7Fh, where the kernel reads it with the year and writes it when it sets the clock.
    rtc.ram[0x7f] = rtc.encode(t.year / 100);
}
void core::sync_rtc_pio() {
    JSM_RTC &pio = pios.rtc.rtc;
    if (pio.reseed) {
        const rtc_datetime &source = pio.source == RTC_SOURCE_USER ? pio.user : pio.wall;
        if (pio.source == RTC_SOURCE_USER || pio.wall_valid) set_rtc_utc(seconds_from_civil(source) - pio.utc_offset);
        pio.reseed = false;
    }
    const i64 utc = rtc_utc();
    if (utc >= 0) pio.game = civil_from_seconds(utc + pio.utc_offset);
}
bool core::get_current_rtc_epoch(i64 &epoch_out) {
    epoch_out = rtc_utc();
    return epoch_out >= 0;
}
bool core::set_current_rtc_epoch(i64 epoch) {
    if (epoch < 0) return false;
    set_rtc_utc(epoch);
    JSM_RTC &pio = pios.rtc.rtc;
    pio.user = civil_from_seconds(epoch + pio.utc_offset); pio.source = RTC_SOURCE_USER; pio.reseed = false;
    sync_rtc_pio();
    return rtc_utc() == epoch;
}
void core::reset() {
    dsps_off = dsp_off_request.load(std::memory_order_relaxed);
    dsp_held = {};
    eeprom.rebase_clock(master_cycles);
    publish_eeprom();
    apply_console_options(); // the kernel reads the EEPROM as it boots
    cpu.reset();
    master_cycles = frames = 0;
    next_deadline = 0;
    optical_ready_at = optical_spin_up_ticks; // power-on spins the DVD up
    cpu_ticks = 0;
    cpu_clock.rebase(0, 0);
    cpu_slice = {};
    // RESET zeroes the TSC.
    dynamic.tsc_carry = dynamic.cpu_cycles = dynamic.idle_cycles = 0;
    dynamic.cpu_time = dynamic.slice_serve_board = 0;
    dynamic.idle_at_gap = dynamic.gap_after_park = false;
    dynamic.gap_charge_start = dynamic.charged_cycles;
    dynamic.pacer.frames = 0;
    if (dynamic.enabled && dynamic.clock.anchored) {
        dynamic.clock.anchor(dynamic.host.counter(), 0);
        dynamic_refresh_tsc();
    }
    stopped = {};
    guest_power_off = false;
    chain_unavailable = false;
    mcpx_visible = true;
    sio_config = false;
    sio_index = sio_ldn = 0;
    sio_regs = {};
    uart.reset();
    for (auto &controller : pic) controller.reset();
    rtc.reset_control(); rtc.uip = false; rtc_clock = {};
    pit.reset(); pit_observed = {};
    irq_routes = {}; device_irqs.reset();
    for (auto &pin : irq_pins) pin.mux.reset();
    pci_address = 0;
    lpc_bar = 1;
    lpc_command = 0;
    lpc_control81 = {};
    host_link = {};
    lpc_link = {};
    legacy_nmi = {};
    gpu_vblank_at = 0;
    gpu_renderer_poll_at = 0;
    frame_event_at = frame_cycles;
    host_boot = {};
    lpc_boot = {};
    dram_pci = {};
    usb_pci = {};
    for (auto &controller : usb) controller.reset();
    smbus_pci = {};
    kernel_watch = {};
    guest_exceptions = {};
    stuck_watch = {};
    ide_pci = {}; ata.reset(); ide_done_at = ide_done_cpu = 0; hdd_timing.reset(0); dvd_timing.reset(0);
    net_pci = {}; net.reset();
    pull_job_wait(~0u); // TEMP
    {
        apu_lock held(*this);
        aci_pci = {}; aci.reset(); aci_apu_fed = false; aci_tap_pair = {};
        surround.age = ~0u; surround.nodes = 0;
        apu_pci = {}; apu.reset();
        rebase_apu_thread();
    }
    smbus = {};
    gpu.reset();
    encoder = {};
    {
        const bool tray_open = smc.tray_open; // mechanical: a reset leaves the tray where it is
        smc = {};
        smc.tray_open = tray_open;
        smc_challenge_cpu = 0;
    }
    smc.av_pins = av_pack; // the cable attached: 6 the standard composite cable (AVIP mode pins 110)
    agp = {};
    host_agp = {}; gpu_agp = {};
    gpu_pci = {};
    // Reset revokes BAR decode.
    if (shared_ram) cpu.physical_decode_changed();
    host_dram_84 = 0;
    provisional_pci = 0;
    tco_control = 0;
    reset_control = 0;
    reset_control_request = false;
    pm_fixed = {}; pm_gpe = {}; pm_timer_observed = 0;
    pm1_control = 0;
    resume_enable = 0x2200;
    gpio = {};
    gpio_field = false;
#if XBOX_BOOT_DIAG
    capture = {};
    record(event_kind::reset, 0xfffffff0);
#endif
}
void core::run_cycles(u64 count) {
    if (!firmware_ready || stopped.valid) return;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    if (!shared_ram) {
        chain_unavailable = true;
        return;
    }
#endif
    const u64 target = master_cycles + count;
    next_deadline = static_cast<i64>(target);
    const i32 reason = X86_FAULT_SETJMP(cpu.fault_context());
    cpu.fpu.apply_host_control();
    if (reason) {
        cpu.host_work_abandoned();
        const u32 cost = reason == 1 ? cpu.finish_fault_step() : reason == 2 ? cpu.interrupted_step_cycles() : 0;
        const u32 settled = cpu.settle_virtual_block_escape(cost, reason != 3);
        if (dynamic.enabled) dynamic.cpu_cycles += settled;
        else {
            cpu_ticks += settled;
            master_cycles = cpu_slice.active ? cpu_slice.end(cpu_clock, cpu_ticks)
                                             : std::max(master_cycles, cpu_clock.board_at(cpu_ticks));
        }
        if (reason == 3) cpu.native_finish_host_mmu_bail();
        if (!(reason == 3 && cpu.has_native_code_write_ci_resume())) cpu.end_virtual_block();
        if (dynamic.slice_active) end_dynamic_slice(false);
#if XBOX_BOOT_DIAG
        record(event_kind::fault, reason);
#endif
    }
    while (!stopped.valid && master_cycles < target) {
        jsm::stall::step(frames, master_cycles);
        advance_devices(master_cycles);
        if (stopped.valid) break;
        if (title_eip_watch && cpu.regs.EIP - 0x10000u < title_eip_watch && title_runs(title_fixes_for, true))
            [[unlikely]] apply_title_fixes();
        if (dynamic.enabled) {
            hold_ide_for_cpu();
            hold_smc_for_cpu();
        }
        if (dynamic.enabled && gpu.pull_deferred && !pull_job.on && cpu.halted && !(cpu.pin_INTR && cpu.regs.F.IF) && !cpu.pin_NMI &&
            !cpu.virtual_block_is_active()) take_deferred_pull_idle(); // TEMP
        next_deadline = static_cast<i64>(std::min(target, device_deadline()));
        if (dynamic.enabled) {
            begin_dynamic_slice(static_cast<u64>(next_deadline));
            const bool idle = cpu.halted && !(cpu.pin_INTR && cpu.regs.F.IF) && !cpu.pin_NMI &&
                              !cpu.virtual_block_is_active();
            if (idle) {
                if (apu_thread.enabled) apu_publish_horizon(dynamic.event_board);
                const u64 asleep = dynamic.host.counter();
                dynamic.pacing_wait = true;
                const jsm::stall::scope timed("halted (the CPU's HLT, the host waits for the event)");
                dynamic.host.wait_until(counter_at(dynamic.event_board));
                dynamic.pacing_wait = false;
                dynamic.idle_wait_ticks += dynamic.host.counter() - asleep;
            }
            else if (!(dynamic.paced && next_deadline == dynamic_unbounded_deadline && pace_dynamic_slice())) {
                const jsm::stall::scope timed("guest code (the CPU's slice)");
                cpu.run(&dynamic.cpu_cycles, &next_deadline, static_cast<u64>(dynamic_unbounded_deadline));
            }
            if (!idle && cpu.wait_parked && park_wait_loop()) end_dynamic_slice(true, dynamic.park_board);
            else end_dynamic_slice(idle);
        } else {
            cpu_slice.begin(cpu_clock, master_cycles, static_cast<u64>(next_deadline), cpu_ticks);
            const jsm::stall::scope timed("guest code (the CPU's slice)");
            cpu.run(&cpu_ticks, &cpu_slice.deadline, static_cast<u64>(cpu_slice.deadline));
            master_cycles = cpu_slice.end(cpu_clock, cpu_ticks);
        }
        advance_devices(master_cycles);
    }
}

#if XBOX_BOOT_DIAG
u32 core::diagnostic_step() {
    if (!firmware_ready || stopped.valid) return 0;
    const i32 reason = X86_FAULT_SETJMP(cpu.fault_context());
    cpu.fpu.apply_host_control();
    u32 cost;
    if (reason) {
        cost = reason == 1 ? cpu.finish_fault_step() : cpu.interrupted_step_cycles();
        record(event_kind::fault, reason);
    } else cost = cpu.step();
    cpu_ticks += cost;
    master_cycles = std::max(master_cycles, cpu_clock.board_at(cpu_ticks));
    return cost;
}
#endif
u32 core::step_master(u32 cycles) { run_cycles(cycles); return 0; }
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
    if (!std::strcmp(key, "xbox_cpu_cycles") && value >= 0 && value <= 1)
        cpu_cycles_request.store(value, std::memory_order_release);
    if (!std::strcmp(key, "xbox_dsp_emulation") && value >= 0 && value <= 1) {
        dsp_off_request.store(value == 0, std::memory_order_relaxed);
        if (!frames && !cpu_ticks) dsps_off = value == 0;
    }
    if (!std::strcmp(key, "xbox_network") && value >= 0 && value <= 2)
        network_request.store(value, std::memory_order_release);
    if (!std::strcmp(key, "xbox_drive_timing") && value >= 0 && value <= 2) {
        drive_timing_option = static_cast<drive_timing>(value);
        drive_timing_mode = title_drive_timing >= 0 ? static_cast<drive_timing>(title_drive_timing) : drive_timing_option;
    }
    if (!std::strcmp(key, "xbox_cpu") && value >= 0 && value <= 1 && !frames && !cpu_ticks) {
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
            console_options.*setting.field = value; console_setting = true;
        }
    if (!std::strcmp(key, "xbox_av_pack") && value >= 0 && value <= 2) {
        static constexpr u8 packs[3]{6, 4, 1};
        av_pack = packs[value]; console_setting = true;
    }
    if (console_setting && !frames && !cpu_ticks) {
        smc.av_pins = av_pack;
        apply_console_options();
    }
}
void core::apply_console_options() {
    // The kernel's clock-valid pattern, 55h AAh over CMOS 10h-6Fh and 80h-FFh as the kernel writes it
    // when the dashboard sets the clock; without it the dashboard asks for the time. The century
    // (7Fh), which the kernel reads with the year.
    if (console_options.time_zone == 1 && rtc.ram && rtc.ram_size >= 256) {
        for (u32 at = 0x10; at < 0x100; ++at)
            if (at < 0x70 || at >= 0x80) rtc.ram[at] = at & 1 ? 0xaa : 0x55;
        if (!rtc.ram[0x7f]) rtc.ram[0x7f] = rtc.encode(20);
    }
    console_settings settings = console_options;
    if (settings.video_mode == 4) settings.video_mode = disc_widescreen.load(std::memory_order_relaxed) ? 3 : 1;
    // The first the disc's title allows: North America, Japan, then Europe.
    if (settings.region == 4) {
        const u32 allowed = disc_regions.load(std::memory_order_relaxed);
        settings.region = allowed & 1 ? 1 : allowed & 2 ? 2 : allowed & 4                               ? 3 : 0;
    }
    if (!eeprom.loaded || !apply_console_settings(eeprom.bytes, settings, host_zone_known ? &host_zone : nullptr))
        return;
    eeprom.dirty = true;
    publish_eeprom();
}
void core::apply_timing_request() {
    const i32 request = timing_request.exchange(-1, std::memory_order_acq_rel);
    if (request < 0) return;
    if (lockstep && request != static_cast<i32>(timing::fixed)) {
        std::fprintf(stderr, "[xbox-clock] lockstep keeps LLE timing (frame %llu)\n",
                     static_cast<unsigned long long>(frames));
        return;
    }
    const auto wanted = static_cast<timing>(request);
    if (wanted == timing::fixed) {
        if (dynamic.enabled) leave_dynamic_timing();
        return;
    }
    const bool paced = wanted == timing::paced;
    if (!dynamic.enabled) enter_dynamic_timing(paced);
    else if (paced != dynamic.paced) set_dynamic_pacing(paced);
}
void core::set_dynamic_pacing(bool paced) {
    DYNAMIC::restart_pacer(dynamic, paced);
    cpu.set_dynamic_timing(true, paced);
    apply_fence_policy();
    apu_set_async(!paced && !(test_env("XBOX_APU_ASYNC") && !std::strcmp(test_env("XBOX_APU_ASYNC"), "0")));
    // TEMP: the pull job is uncapped's (start_pull_job).
    if (host_call && apu_thread.enabled)
        host_call([](void *board) {
            auto &b = *static_cast<core *>(board);
            if (b.dynamic.paced) b.stop_pull_job(); else b.start_pull_job();
            return 0;
        }, this);
    std::fprintf(stderr, "[xbox-clock] timing now HLE/%s (frame %llu)\n", paced ? "paced" : "uncapped",
                 static_cast<unsigned long long>(frames));
}
bool core::enter_dynamic_timing(bool paced) {
    if (!dynamic_host_ready) {
        std::fprintf(stderr, "[xbox-clock] HLE timing needs a resident host (EL1, WHP) with its service "
                             "timer: the machine stays LLE\n");
        return false;
    }
    dynamic.cpu_cycles = cpu.cpu_clock();
    DYNAMIC::enter_dynamic(dynamic, dynamic.clock, cpu, paced,
                           DYNAMIC::board_tsc(master_cycles, timing_hz, cpu_tick_hz / 100));
    dynamic.enabled = true;
    dynamic.live = dynamic.slice_active = false;
    gpu.hand_over_by_progress = true;
    apply_fence_policy();
    if (host_call)
        host_call([](void *board) {
            auto &b = *static_cast<core *>(board);
            b.reset_dsp_code();
            b.start_apu_thread();
            return 0;
        }, this);
    timing_generation.fetch_add(1, std::memory_order_release);
    if (frames || console_diagnostics)
        std::fprintf(stderr, "[xbox-clock] LLE gives way to HLE/%s (frame %llu)\n", paced ? "paced" : "uncapped",
                     static_cast<unsigned long long>(frames));
    return true;
}
void core::leave_dynamic_timing() {
    if (apu_thread.worker.joinable()) {
        finish_apu_thread_work();
        if (host_call)
            host_call([](void *board) {
                auto &b = *static_cast<core *>(board);
                b.stop_apu_thread();
                b.reset_dsp_code();
                return 0;
            }, this);
    }
    DYNAMIC::leave_dynamic(dynamic, dynamic.host, cpu, dynamic.cpu_cycles);
    cpu_ticks = dynamic.cpu_cycles;
    cpu_clock.rebase(master_cycles, cpu_ticks);
    dynamic.enabled = dynamic.live = dynamic.slice_active = false;
    frame_event_at = master_cycles + frame_cycles;
    gpu.hand_over_by_progress = false;
    apply_fence_policy();
    timing_generation.fetch_add(1, std::memory_order_release);
    std::fprintf(stderr, "[xbox-clock] HLE timing gives way to LLE (frame %llu)\n",
                 static_cast<unsigned long long>(frames));
}
void core::apply_fence_policy() {
    honest_fences = forced_fences == 1 || (forced_fences == 0 && dynamic.enabled && !dynamic.paced);
    if (gpu.host.renderer.drawn) gpu.host.renderer.finished = honest_fences ? gpu.host.renderer.drawn : nullptr;
}
void core::update_display_aspect() {
    auto &display = pios.display.display;
    // The HD modes (720p, 1080i: 1280 columns and more) are 16:9 whatever the setting; at 480 lines
    // it is EEPROM 94h bit 16, the dashboard's Widescreen.
    const bool widescreen = display.pixelometry.cols.visible >= 1280 ||
        (eeprom.loaded && (eeprom.bytes[0x96] & 1) && disc_widescreen.load(std::memory_order_relaxed));
    const u32 width = widescreen ? 16 : 4;
    if (display.geometry.physical_aspect_ratio.width == width) return;
    display.set_physical_aspect(width, widescreen ? 9 : 3);
    std::fprintf(stderr, "[xbox] picture now %s (frame %llu)\n", widescreen ? "16:9" : "4:3",
                 static_cast<unsigned long long>(frames));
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
void core::apply_sse_exact_request() {
    const i32 request = sse_exact_request.exchange(-1, std::memory_order_acq_rel);
    if (request < 0 || !cpu.set_sse_exact_flags(request != 0)) return;
    std::fprintf(stderr, "[xbox] SSE status flags now %s (frame %llu)\n", request ? "exact" : "fast",
                 static_cast<unsigned long long>(frames));
}
void core::apply_power_request() {
    u8 request = smc.power_request;
    if (!request && !reset_control_request) [[likely]] return;
    smc.power_request = 0;
    if (reset_control_request && !request) request = SMC::core::power_reset; // CF9: a reset
    reset_control_request = false;
    if (request == SMC::core::power_off) {
        guest_power_off = true;
        return;
    }
    // The SMC runs on through a reset: its scratch register, the kernel's notes to the boot after
    // (the tray to open, the short animation, the dashboard to start), stays. A power cycle clears it.
    const u8 scratch = smc.scratch;
    reset();
    if (request == SMC::core::power_reset) smc.scratch = scratch;
}
u32 core::finish_frame() {
    jsm::stall::entered_frame();
    // TEMP: a frame's end, and whoever gets the frame after it (a screenshot, the frontend), read and write the GPU's state.
    pull_job_wait(~0u);
    struct job_done_at_return { core &board; ~job_done_at_return() { board.pull_job_wait(~0u); } } job_done{*this};
    gpu.defer_flip_pull = dynamic.enabled && (deferred_pull_ns || pull_job.on); // TEMP
    frame_stats.run_start_ns = frame_stats_ns();
    apply_power_request();
    apply_timing_request();
    apply_x87_precision_request();
    apply_sse_exact_request();
    apply_cpu_cycles_request();
    apply_network_request();
    apply_title_fixes();
    gpu.present_interval = title_loaded() ? static_cast<u32>(std::max(0, frame_limit.load(std::memory_order_relaxed))) : 0;
    gpu.title_paces_flips = gpu.present_interval && title_flip_interval;
    update_display_aspect();
    latch_input();
    cpu.begin_ctrans_frame();
    sync_rtc_pio();
    if (gpu.host.capture_render_commands && !gpu.host.renderer.flush) { gpu.host.render_commands.clear(); gpu.host.same_state_serial = 0; }
    dynamic_resume();
    auto &display = pios.display.display;
    const auto start_eip_census = [this] {
        if (eip_census.enabled && !eip_census.started && frames >= eip_census.from_frame) [[unlikely]] {
            eip_census.started = true;
            eip_census.start = cpu.native_debug();
            eip_census.start_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()) .count();
        }
    };
    if (dynamic.enabled) {
        run_cycles(frame_cycles);
        if (!stopped.valid) ++frames;
        start_eip_census();
        if (!skip_frame_output && frontend_shows_renderer_display.load(std::memory_order_relaxed)) {
            picture_for(scanned_geometry());
        } else if (!skip_frame_output) {
            const jsm::stall::scope timed("display frame");
            display_frame();
            display.active_draw_buffer ^= 1;
        }
        {
            const jsm::stall::scope timed("frame end (suspend, frame stats, watches)");
            dynamic_suspend();
            note_frame_stats();
            watch_kernel_launches();
            watch_stuck_guest();
        }
        jsm::stall::left_frame();
        return display.active_draw_buffer;
    }
    if (frame_event_at <= master_cycles) frame_event_at = master_cycles + frame_cycles;
    run_cycles(frame_event_at - master_cycles);
    frame_event_at += frame_cycles;
    if (!stopped.valid) ++frames;
    start_eip_census();
    if (!skip_frame_output) {
        const jsm::stall::scope timed("scan out");
        scan_out();
        display.active_draw_buffer ^= 1;
    }
    {
        const jsm::stall::scope timed("frame end (suspend, frame stats, watches)");
        dynamic_suspend();
        note_frame_stats();
        watch_kernel_launches();
        watch_stuck_guest();
    }
    jsm::stall::left_frame();
    return display.active_draw_buffer;
}

void core::latch_input() {
    std::unique_lock<std::mutex> lock;
    if (frame_input_mutex) lock = std::unique_lock<std::mutex>(*frame_input_mutex);
    const bool latched = !dynamic.enabled;
    for (auto &port : controller_ports) {
        if (!port.plugged) continue;
        if (latched) port.plugged->pad.latch();
        else port.plugged->pad.unlatch();
    }
    if (input_latched) input_latched(latched);
}
void core::get_framevars(framevars &out) {
    out = {};
    out.master_frame = frames;
    out.master_cycle = master_cycles * 733 / 1000; // as 733 MHz cycles
    out.cpu_cycle_valid = true;
    out.power_off_requested = guest_power_off;
    if (dynamic.enabled) {
        out.cpu_cycle = dynamic.cpu_cycles / 100;
        out.cpu_idle_cycle = dynamic.idle_cycles / 100;
        out.cpu_fence_cycle = dynamic.charged_cycles / 100;
        return;
    }
    out.cpu_cycle = cpu.timestamp_cycles(cpu.cpu_clock());
    out.cpu_idle_cycle = (cpu.idle_ticks + cpu.wait_idle_ticks) / cpu.timestamp_tick_divisor;
}
void core::describe_io() {
    if (io_described) return;
    io_described = true;
    setup_media();
    pios.chassis.init(HID_CHASSIS, true, true, true, true);
    auto &power = pios.chassis.chassis.digital_buttons.emplace_back();
    std::snprintf(power.name, sizeof power.name, "Power");
    power.common_id = DBCID_ch_power; power.state = 1;
    auto &reset = pios.chassis.chassis.digital_buttons.emplace_back();
    std::snprintf(reset.name, sizeof reset.name, "Reset"); reset.common_id = DBCID_ch_reset;
    pios.rtc.init(HID_RTC, true, true, false, false);
    pios.rtc.rtc.present = pios.rtc.rtc.has_date = true;
    std::snprintf(pios.rtc.rtc.label, sizeof pios.rtc.rtc.label, "MCPX RTC");
    pios.audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    pios.audio.audio_channel.sample_rate = 48000;
    pios.audio.audio_channel.left = pios.audio.audio_channel.right = 1;
    pios.audio.audio_channel.num = 2;
    // The 5.1 the console mixes for its encoder DSP.
    pios.audio.audio_channel.max_channels = 6;
    pios.audio.audio_channel.layout = JSM_AUDIO_5_1;
    pios.display.init(HID_DISPLAY, true, true, false, true);
    auto &display = pios.display.display;
    display.kind = jsm::CRT;
    display.enabled = true;
    display.fps = 60;
    // The largest picture the CRTC scans out: 1080i's 1920x1080 on the HDTV pack.
    display.cur_output_width = display.pixelometry.cols.visible = 640;
    display.cur_output_height = display.pixelometry.rows.visible = 480;
    display.pixelometry.cols.max_visible = max_picture_width;
    display.pixelometry.rows.max_visible = max_picture_height;
    display.pixelometry.outbuf_info = {max_picture_width, max_picture_height};
    display.geometry.physical_aspect_ratio = {4, 3};
    display.cur_output_bpp = 32;
    for (u32 i = 0; i < 2; ++i) {
        display.allocate_output(i, static_cast<size_t>(max_picture_width) * max_picture_height * 4);
        std::fill_n(static_cast<u32 *>(display.output[i]), static_cast<size_t>(max_picture_width) * max_picture_height, 0xff000000u);
    }
}
}
jsm_system *xbox_new(const system_config &config) { return new XBOX::core(config); }
