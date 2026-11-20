#include "component/cpu/x86/host_mmu/cpu.h"
#include "helpers/page_aligned_ram.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <csignal>
#include <thread>

#include "helpers/int.h"
#include "helpers/debug.h"
#include "helpers/physical_io.h"
#include "helpers/hardware_session.h"
#include "helpers/sys_interface.h"
#include "helpers/debugger/debugger.h"
#include "helpers/debugger/gdbstub.h"

#include "pc.h"
#include "pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"

jsm_system *pc_new(const system_config &cfg)
{
    return new PC::core(cfg);
}

void pc_delete(jsm_system *jsm)
{
    delete static_cast<PC::core *>(jsm);
}

namespace PC {

#include "pc_frame_gate.inc"

void core::sample_mouse() {
    if (attached_mouse) attached_mouse.tick();
    if (attached_ps2_mouse && !timed_mouse_reports() && attached_ps2_mouse.tick())
        kbc_kick(KBC8042::core::PS2_BYTE_NS);
}

void core::receive_keyboard_byte(void *context, u8 value) {
    static_cast<core *>(context)->kbc.push_host_scancode(value);
}

void core::sample_keyboard() {
    if (attached_keyboard && attached_keyboard.poll(this, receive_keyboard_byte))
        kbc_kick(KBC8042::core::PS2_BYTE_NS);
}

static bool gameport_axis_high(u64 elapsed, u16 value, u64 cpu_hz) {
    const u64 microseconds = 24 + static_cast<u64>(value) * 700 / 65535;
    return elapsed < cpu_hz * microseconds / 1'000'000;
}

u8 core::gameport_read() {
    if (sound_type != sound_kind::sb16 || !attached_gameport) return 0xFF;
    const pc_device::gameport_sample sample = attached_gameport.sample();
    const u64 elapsed = clock.now() - io.gameport_strobe;
    u8 result = 0xCC;
    if (gameport_axis_high(elapsed, sample.x, clock.timing_hz())) result |= 0x01;
    if (gameport_axis_high(elapsed, sample.y, clock.timing_hz())) result |= 0x02;
    if (!sample.button_1) result |= 0x10;
    if (!sample.button_2) result |= 0x20;
    return static_cast<u8>(result | 0xC0);
}

static bool pc_attach_hard_disk(core &machine, read_file_buf &file) {
    auto *bytes = static_cast<u8 *>(file.buf.ptr);
    const u64 size = file.reference_only ? file.file_size : file.buf.size;
    if (size < 512 || size % 512) {
        printf("\n[pc] hard disk image %s is invalid", file.name);
        return false;
    }

    char full_path[520];
    snprintf(full_path, sizeof full_path, "%s/%s", file.path, file.name);
    machine.hdd_mapping.release();
    machine.hdd_image.clear();
    machine.ata.image = nullptr;
    machine.ata.image_size = 0;

    std::string map_error;
    const bool exclusive = file.file_offset == 0;
    if (machine.hdd_mapping.map_file(full_path, file.file_offset, size, true, exclusive, map_error)) {
        machine.ata.image = machine.hdd_mapping.ptr;
        machine.ata.image_size = machine.hdd_mapping.sz;
    } else if (bytes && size <= SIZE_MAX) {
        machine.hdd_image.assign(bytes, bytes + static_cast<size_t>(size));
        machine.ata.image = machine.hdd_image.data();
        machine.ata.image_size = machine.hdd_image.size();
        printf("\n[pc] hard disk mapping unavailable (%s); using memory backing", map_error.c_str());
    } else {
        printf("\n[pc] hard disk image %s could not be mapped: %s", file.name, map_error.c_str());
        return false;
    }
    machine.configure_disk_geometry();
    printf("\n[pc] hard disk staged: %s (%llu bytes, %s)", file.name, static_cast<unsigned long long>(size),
        machine.hdd_mapping.is_mapped() ? "mapped" : "memory");
    return true;
}

static void pcJ_IO_insert_disk(jsm_system *jsm, physical_io_device &pio, multi_file_set &mfs) {
    auto *th = static_cast<core *>(jsm);
    for (auto &f : mfs.files) {
        auto *p = static_cast<u8 *>(f.buf.ptr);
        size_t sz = f.buf.size;
        if (sz <= 2949120) {
            th->floppy_image.assign(p, p + sz);
            if (!th->floppy_disc.load_img(th->floppy_image.data(), th->floppy_image.size()))
                printf("\n[pc] floppy image %s: unrecognized size", f.name);
            th->fdc.media = &th->floppy_disc;
            pio.disc_drive.media_present = th->floppy_disc.present;
            snprintf(th->floppy_name, sizeof(th->floppy_name), "%s", f.name);
            printf("\n[pc] floppy staged: %s (%zu bytes)", f.name, sz);
        } else
            pio.disc_drive.media_present = pc_attach_hard_disk(*th, f);
    }
}

static void pcJ_IO_remove_disc(jsm_system *) {}

static void pcJ_IO_insert_hard_disk(jsm_system *jsm, physical_io_device &pio, multi_file_set &mfs) {
    pio.disc_drive.media_present = false;
    if (mfs.files.empty()) return;
    auto &machine = *static_cast<core *>(jsm);
    pio.disc_drive.media_present = pc_attach_hard_disk(machine, mfs.files.front());
    if (pio.disc_drive.media_present && machine.media_inserted) machine.media_inserted(machine);
}

static void pcJ_IO_remove_hard_disk(jsm_system *jsm) {
    auto *machine = static_cast<core *>(jsm);
    machine->hdd_mapping.release();
    machine->ata.image = nullptr;
    machine->ata.image_size = 0;
    machine->hdd_image.clear();
}

static void pcJ_IO_insert_cd(jsm_system *jsm, physical_io_device &, multi_file_set &mfs)
{
    auto *th = static_cast<core *>(jsm);
    if (mfs.files.empty() && !mfs.has_disc_image && mfs.disc_toc.empty()) return;
    mfs.prefer_mmap = true;
    if (!th->cdrom.open_disc(mfs))
        printf("\n[pc] could not open CD image %s", mfs.files.empty() ? "<disc image>" : mfs.files[0].name);
    else {
        printf("\n[pc] CD-ROM: %s (%llu MB)", mfs.files.empty() ? "<disc image>" : mfs.files[0].name,
               static_cast<unsigned long long>(th->cdrom.size_bytes / 1024 / 1024));
        if (th->media_inserted) th->media_inserted(*th);
    }
}

static void pcJ_IO_remove_cd(jsm_system *jsm) { static_cast<core *>(jsm)->cdrom.close(); }


void core::setup_crt(JSM_DISPLAY &d)
{
    d.kind = jsm::CRT;
    d.enabled = true;
    d.fps = clock.fps;

    d.pixelometry.cols.left_hblank = 0;
    d.pixelometry.cols.visible = 720;
    d.pixelometry.cols.max_visible = VGA_STRIDE;
    d.pixelometry.cols.right_hblank = 180;
    d.pixelometry.offset.x = 0;

    d.pixelometry.rows.top_vblank = 0;
    d.pixelometry.rows.visible = 400;
    d.pixelometry.rows.max_visible = VGA_MAX_ROWS;
    d.pixelometry.rows.bottom_vblank = 49;
    d.pixelometry.offset.y = 0;

    d.geometry.physical_aspect_ratio.width = 4;
    d.geometry.physical_aspect_ratio.height = 3;

    d.pixelometry.overscan.left = d.pixelometry.overscan.right = 0;
    d.pixelometry.overscan.top = d.pixelometry.overscan.bottom = 0;
}

void core::set_display_size(u32 w, u32 h, bool graphics) {
    auto &d = pios.display.display;
    d.set_visible_area(w, h);
    const f64 fps = graphics ? CLOCK::GRAPHICS_FPS : CLOCK::TEXT_FPS;
    const u32 total_lines = graphics ? std::max<u32>(525, h + 45) : 449;
    clock.set_video_timing(fps, h, total_lines);
    d.set_fps(clock.fps);
    d.pixelometry.rows.bottom_vblank = clock.lines_per_frame - h;
}

void core::describe_io()
{
    if (jsm.described_inputs) return;
    jsm.described_inputs = true;

    pios.chassis.init(HID_CHASSIS, 1, 1, 1, 1);
    HID_digital_button *button = &pios.chassis.chassis.digital_buttons.emplace_back();
    snprintf(button->name, sizeof(button->name), "Power");
    button->state = 1;
    button->common_id = DBCID_ch_power;
    button = &pios.chassis.chassis.digital_buttons.emplace_back();
    snprintf(button->name, sizeof(button->name), "Reset");
    button->common_id = DBCID_ch_reset;

    pios.floppy.init(HID_DISC_DRIVE, 1, 1, 1, 0);
    pios.floppy.disc_drive.mechanism = DDM_floppy;
    pios.floppy.disc_drive.insert_disc = &pcJ_IO_insert_disk;
    pios.floppy.disc_drive.remove_disc = &pcJ_IO_remove_disc;

    pios.cdrom.init(HID_DISC_DRIVE, 1, 1, 1, 0);
    pios.cdrom.disc_drive.mechanism = DDM_slot_load;
    pios.cdrom.disc_drive.insert_disc = &pcJ_IO_insert_cd;
    pios.cdrom.disc_drive.remove_disc = &pcJ_IO_remove_cd;

    pios.display.init(HID_DISPLAY, 1, 1, 0, 1);
    setup_crt(pios.display.display);
    pios.display.display.allocate_output(0, static_cast<size_t>(VGA_STRIDE) * VGA_MAX_ROWS * 4);
    pios.display.display.allocate_output(1, static_cast<size_t>(VGA_STRIDE) * VGA_MAX_ROWS * 4);
    pios.display.display.output_debug_metadata[0] = calloc(257, sizeof(u32));
    pios.display.display.output_debug_metadata[1] = calloc(257, sizeof(u32));
    cur_output = static_cast<u8 *>(pios.display.display.output[0]);
    pios.display.display.active_draw_buffer = 0;

    pios.audio.init(HID_AUDIO_CHANNEL, 1, 1, 0, 1);
    pios.audio.audio_channel.sample_rate = 44100;
    pios.audio.audio_channel.left = 1;
    pios.audio.audio_channel.right = 1;

    pios.cmos.init(HID_NVRAM, 1, 1, 0, 0);
    snprintf(pios.cmos.nvram.label, sizeof(pios.cmos.nvram.label), "CMOS");
    persistent_store &store = pios.cmos.nvram.store;
    store.requested_size = board == board_kind::bx6 ? 256 : 128;
    store.fill_value = 0;
    store.persistent = true;
    store.ready_to_use = false;
    snprintf(store.ext, sizeof(store.ext), "cmos");

    pios.rtc.init(HID_RTC, 1, 1, 0, 0);
    pios.rtc.rtc.present = true;
    pios.rtc.rtc.has_date = true;
    snprintf(pios.rtc.rtc.label, sizeof(pios.rtc.rtc.label), "PC/AT RTC");

    pios.hard_disk.init(HID_DISC_DRIVE, 1, 1, 1, 0);
    pios.hard_disk.disc_drive.mechanism = DDM_generic_attach;
    pios.hard_disk.disc_drive.insert_disc = &pcJ_IO_insert_hard_disk;
    pios.hard_disk.disc_drive.remove_disc = &pcJ_IO_remove_hard_disk;
}

bool core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    hardware_catalog &catalog = get_hardware_catalog();
    const device_type_description *keyboard_type = catalog.find_device_type({"pc.keyboard.at"});
    const device_type_description *mouse_type = catalog.find_device_type({"pc.mouse.serial"});
    if (!keyboard_type || !mouse_type) {
        error.kind = SEK_unknown_device_type;
        error.item_id = !keyboard_type ? "pc.keyboard.at" : "pc.mouse.serial";
        error.message = "IBM PC peripheral type is not registered";
        return false;
    }
    device_instance *keyboard_device = session.create_independent_device(*keyboard_type, 0, error);
    if (!keyboard_device ||
        !session.attach(root_device_id, {"keyboard"}, keyboard_device->id, {"computer"}, DR_attached, error))
        return false;
    device_instance *mouse_device = session.create_independent_device(*mouse_type, 0, error);
    if (!mouse_device ||
        !session.attach(root_device_id, {"serial_mouse"}, mouse_device->id, {"computer"}, DR_attached, error))
        return false;

    auto add_installed = [&](const char *type_id, void *object,
                             device_ownership ownership = DO_installed) -> device_instance * {
        const device_type_description *type = catalog.find_device_type({type_id});
        if (!type) {
            error.kind = SEK_unknown_device_type;
            error.item_id = type_id;
            error.message = "IBM PC installed device type is not registered";
            return nullptr;
        }
        device_instance *device = session.add_owned_device(root_device_id, *type, ownership, object, nullptr, error);
        return device && session.contain(root_device_id, device->id, error) ? device : nullptr;
    };

    if (!add_installed("pc.at_chipset", this, DO_integrated)) return false;

    const char *cpu_type_id = nullptr;
    switch (cpu_type) {
        case cpu_kind::i8086: cpu_type_id = "pc.cpu.8086"; break;
        case cpu_kind::i80286: cpu_type_id = "pc.cpu.80286"; break;
        case cpu_kind::i80386: cpu_type_id = "pc.cpu.80386"; break;
        case cpu_kind::i80486: cpu_type_id = "pc.cpu.80486"; break;
        case cpu_kind::i80586: cpu_type_id = "pc.cpu.80586"; break;
        case cpu_kind::pentium2: cpu_type_id = "pc.cpu.pentium_2"; break;
        case cpu_kind::pentium3: cpu_type_id = "pc.cpu.pentium_3"; break;
    }
    if (!add_installed(cpu_type_id, this)) return false;

    const char *ram_type_id = nullptr;
    switch (RAM_size / (1024 * 1024)) {
        case 1: ram_type_id = "pc.ram.1_mb"; break;
        case 4: ram_type_id = "pc.ram.4_mb"; break;
        case 8: ram_type_id = "pc.ram.8_mb"; break;
        default: ram_type_id = "pc.ram.12_mb"; break;
    }
    if (!add_installed(ram_type_id, RAM)) return false;

    const char *bios_type_id = requested_bios == bios_kind::bx6 ? "pc.bios.bx6"
                             : requested_bios == bios_kind::seabios                  ? "pc.bios.seabios"
                             : requested_bios == bios_kind::bochs                    ? "pc.bios.bochs"
                                                                    : "pc.bios.micronics";
    if (!add_installed(bios_type_id, this)) return false;

    if (agp_card && !add_installed("pc.video.geforce3_ti500", agp_card.get())) return false;

    device_instance *sound_device = nullptr;
    if (sound_type != sound_kind::none) {
        sound_device = add_installed(
            sound_type == sound_kind::adlib ? "pc.sound.adlib" : "pc.sound.sound_blaster_16",
            sound_type == sound_kind::adlib ? static_cast<void *>(&opl3) : static_cast<void *>(this));
        if (!sound_device) return false;
    }

    if (sound_type == sound_kind::sb16) {
        const device_type_description *joystick_type = catalog.find_device_type({"pc.joystick.gameport"});
        if (!joystick_type) {
            error.kind = SEK_unknown_device_type;
            error.item_id = "pc.joystick.gameport";
            error.message = "IBM PC gameport joystick type is not registered";
            return false;
        }
        device_instance *joystick = session.create_independent_device(*joystick_type, 0, error);
        if (!joystick ||
            !session.attach(sound_device->id, {"gameport"}, joystick->id, {"gameport"},
                DR_attached, error))
            return false;
    }

    return add_installed("pc.drive.floppy", this) && add_installed("pc.drive.ata_hard_disk", this) &&
        add_installed("pc.drive.atapi_cdrom", this);
}

void core::set_audio_ring(audio_output_ring *ring)
{
    audio_ring = ring;
}

void core::play() {}
void core::pause() {}
void core::stop() {}

void core::get_framevars(framevars &out)
{
    out.master_frame = clock.master_frame;
    out.x = clock.crt.hpos;
    out.scanline = clock.crt.vpos;
    out.master_cycle = clock.master_cycles;
    out.cpu_cycle = clock.dynamic_cpu ? clock.cpu_cycles : clock.master_cycles;
    out.cpu_cycle_valid = true;
    out.cpu_idle_cycle = clock.dynamic ? dynamic_service.idle_cycles : 0;
    cpu.visit([&out](auto &selected_cpu) {
#if defined(PC_CI_RUNTIME_PROFILES)
        out.cpu_profile_valid = selected_cpu.ci_profile_enabled();
        out.executed_instructions = selected_cpu.ci_profile_retired();
        out.executed_blocks = selected_cpu.ci_profile_block_entries();
        for (u32 mode = 0; mode < 4; mode++)
            out.cpu_mode_instructions[mode] = selected_cpu.ci_profile_mode_retired(mode);

#endif
        out.cpu_mode_flags = selected_cpu.diagnostic_mode_flags();
    });
    out.power_off_requested = guest_power_off;
    if (ata.activity) {
        ata.activity = false;
        drive_activity |= 2u;
    }
    out.drive_activity = drive_activity;
}

// The Micronics 386 shipped a pair of byte-interleaved chips, even and odd. A VGA option ROM
// lands at C0000.
void core::load_BIOS(multi_file_set &mfs)
{
    BIOS_micronics_size = 0;
    BIOS_bochs_size = 0;
    BIOS_seabios_size = 0;
    BIOS_bx6_size = 0;
    VGA_micronics_size = 0;
    VGA_bochs_size = 0;
    memset(BIOS_micronics, 0xFF, sizeof(BIOS_micronics));
    memset(BIOS_bochs, 0xFF, sizeof(BIOS_bochs));
    memset(BIOS_bx6, 0xFF, sizeof(BIOS_bx6));
    memset(VGA_micronics, 0xFF, sizeof(VGA_micronics));
    memset(VGA_bochs, 0xFF, sizeof(VGA_bochs));
    auto is_vga_rom = [](const read_file_buf &f) { // 55 AA signature: an option ROM, not a system BIOS
        const u8 *p = static_cast<const u8 *>(f.buf.ptr);
        return f.buf.size >= 2 && p[0] == 0x55 && p[1] == 0xAA;
    };
    // An option ROM whose PCI data structure names NVIDIA, 10DE, is the AGP card's VBIOS: it goes
    // behind the card's ROM BAR.
    auto is_nvidia_rom = [&](const read_file_buf &f) {
        if (!is_vga_rom(f) || f.buf.size < 0x1a) return false;
        const u8 *p = static_cast<const u8 *>(f.buf.ptr);
        const size_t pcir = p[0x18] | (p[0x19] << 8);
        return pcir + 6 <= f.buf.size && !memcmp(p + pcir, "PCIR", 4) && p[pcir + 4] == 0xDE &&
               p[pcir + 5] == 0x10;
    };
    const read_file_buf *even = nullptr, *odd = nullptr, *bochs = nullptr, *seabios = nullptr,
                        *award_bx6 = nullptr,
                        *fallback = nullptr;
    for (const auto &file : mfs.files) {
        if (!file.buf.size) continue;
        if (is_nvidia_rom(file)) {
            if (agp_card) agp_card->load_vbios({static_cast<const u8 *>(file.buf.ptr), file.buf.size});
            continue;
        }
        if (is_vga_rom(file)) {
            const bool is_bochs_vga = strstr(file.name, "VGABIOS") || strstr(file.name, "vgabios");
            u8 *dest = is_bochs_vga ? VGA_bochs : VGA_micronics;
            u32 &dest_size = is_bochs_vga ? VGA_bochs_size : VGA_micronics_size;
            dest_size = static_cast<u32>(std::min(file.buf.size, sizeof(VGA_bochs)));
            memcpy(dest, file.buf.ptr, dest_size);
            continue;
        }
        if (strstr(file.name, "BX6_EG.BIN")) award_bx6 = &file;
        else if (strstr(file.name, "micronics386-even")) even = &file;
        else if (strstr(file.name, "micronics386-odd")) odd = &file;
        else if (strstr(file.name, "BIOS-bochs-latest")) seabios = &file;
        else if (strstr(file.name, "BIOS-bochs") || strstr(file.name, "bochs")) bochs = &file;
        else if (!fallback) fallback = &file;
    }
    if (even && odd) {
        u32 half = static_cast<u32>(std::min(even->buf.size, odd->buf.size));
        half = std::min<u32>(half, sizeof(BIOS_micronics) / 2);
        const auto *ep = static_cast<const u8 *>(even->buf.ptr);
        const auto *op = static_cast<const u8 *>(odd->buf.ptr);
        for (u32 i = 0; i < half; ++i) {
            BIOS_micronics[i * 2] = ep[i];
            BIOS_micronics[i * 2 + 1] = op[i];
        }
        BIOS_micronics_size = half * 2;
    }
    if (!bochs) bochs = fallback;
    if (bochs) {
        BIOS_bochs_size = static_cast<u32>(std::min(bochs->buf.size, sizeof(BIOS_bochs)));
        memcpy(BIOS_bochs, bochs->buf.ptr, BIOS_bochs_size);
    }
    if (seabios) {
        BIOS_seabios_size = static_cast<u32>(std::min(seabios->buf.size, sizeof(BIOS_seabios)));
        memcpy(BIOS_seabios, seabios->buf.ptr, BIOS_seabios_size);
    }
    if (award_bx6 && award_bx6->buf.size == sizeof(BIOS_bx6)) {
        BIOS_bx6_size = sizeof(BIOS_bx6);
        memcpy(BIOS_bx6, award_bx6->buf.ptr, BIOS_bx6_size);
    }
    select_bios(requested_bios);
    reset();
}

void core::select_bios(bios_kind requested) {
    requested_bios = requested;
    // Both Bochs ROMs share the LGPL VGA BIOS; only the Micronics board wants the IBM one.
    const auto pick = [&](bios_kind kind) -> std::pair<const u8 *, u32> {
        switch (kind) {
            case bios_kind::seabios: return {BIOS_seabios, BIOS_seabios_size};
            case bios_kind::bochs: return {BIOS_bochs, BIOS_bochs_size};
            case bios_kind::bx6: return {BIOS_bx6, BIOS_bx6_size};
            default: return {BIOS_micronics, BIOS_micronics_size};
        }
    };
    const auto name = [](bios_kind kind) {
        return kind == bios_kind::bx6 ? "Award BX6" : kind == bios_kind::seabios ? "Bochs rombios32"
             : kind == bios_kind::bochs                                           ? "Bochs" : "Micronics";
    };
    bios_type = requested;
    auto [source, size] = pick(bios_type);
    if (requested == bios_kind::bx6 && size != sizeof(BIOS_bx6)) {
        std::fprintf(stderr, "[pc] required 128 KB BX6_EG.BIN Award ROM is missing\n");
        std::abort();
    }
    if (!size) {
        for (bios_kind candidate : {bios_kind::bochs, bios_kind::seabios, bios_kind::micronics}) {
            auto [alt, alt_size] = pick(candidate);
            if (!alt_size) continue;
            std::fprintf(stderr, "[pc] ERROR: the %s BIOS ROM is missing; booting %s instead\n",
                         name(requested), name(candidate));
            bios_type = candidate;
            source = alt;
            size = alt_size;
            break;
        }
    }
    if (!size) {
        std::fprintf(stderr, "[pc] ERROR: no system BIOS ROM is available; the machine cannot boot\n");
        return;
    }
    memset(BIOS, 0xFF, sizeof(BIOS));
    memcpy(BIOS, source, size);
    bios_base = 0x100000u - size;

    const bool using_bochs = bios_type != bios_kind::micronics;
    const u8 *vga_source = using_bochs ? VGA_bochs : VGA_micronics;
    u32 vga_size = using_bochs ? VGA_bochs_size : VGA_micronics_size;
    if (!vga_size) {
        vga_source = using_bochs ? VGA_micronics : VGA_bochs;
        vga_size = using_bochs ? VGA_micronics_size : VGA_bochs_size;
    }
    memset(vga.rom, 0xFF, sizeof(vga.rom));
    if (vga_size) memcpy(vga.rom, vga_source, vga_size);
    vga.rom_size = vga_size;
    printf("\n[pc] selected %s BIOS (%u KB at %05X), VGA ROM %u KB",
           name(bios_type), size / 1024, bios_base, vga.rom_size / 1024);
}

void core::resize_ram(u32 mb) {
    // CMOS 0x30/0x31 saturate at 64 MB, but the emulator-BIOS path also publishes memory above
    // 16 MB through 0x34/0x35 in 64 KB units. Above 15.625 MB the Micronics 384K remap stops
    // applying.
    mb = std::clamp<u32>(mb, 1, 128);
    const u32 new_size = mb * 1024 * 1024;
    if (new_size == RAM_size) return;
    if (host_mmu_enabled && cpu.visit([](auto &selected) {
            return std::remove_reference_t<decltype(selected)>::hot_slow;
        })) {
        fprintf(stderr,
                "[pc-hostmmu] fatal: HOT/SLOW RAM cannot be resized after backend startup\n");
        std::abort();
    }
    const bool reenable_host_mmu = host_mmu_enabled;
    const bool enable_host_mmu_after_resize = host_mmu_requested || reenable_host_mmu;
    if (reenable_host_mmu) set_host_mmu(false, true);
    auto *new_ram = static_cast<u8 *>(page_aligned_ram::allocate(new_size));
    if (!new_ram) return;
    if (RAM) {
        const u32 copy_size = std::min(RAM_size, new_size);
        for (u32 page = 0; page < (copy_size >> 12); page++)
            memcpy(new_ram + (page << 12), ram_at(page << 12), 4096);
    }
    page_aligned_ram::release(RAM);
    RAM = new_ram;
    RAM_size = new_size;
    refresh_fast_ram();
    if (enable_host_mmu_after_resize) set_host_mmu(true);
}

void core::set_host_mmu(bool enabled, bool internal_teardown) {
    if (!enabled && !internal_teardown) {
        fprintf(stderr,
                "[pc-hostmmu] pointer execution requires the host MMU; ignoring live disable\n");
        return;
    }
    host_mmu_requested = enabled;
    if (enabled == host_mmu_enabled || (enabled && !RAM_size)) return;
    if (enabled) {
        u8 *shared_ram{}, *read_window{}, *write_window{};
        u32 *physical_page{};
        auto client = X86::host_mmu::bind_cpu(cpu);
        client.board = this;
        client.ram_bytes = RAM_size;
        client.lfb_base = DISPI::LFB_BASE;
        client.lfb_bytes = DISPI::LFB_SIZE;
        client.legacy_hole = true;
        client.board_windows = [](void *p, u8 *read, u8 *write, u32 *physical) {
            auto &b = *static_cast<core *>(p);
            b.host_mmu_window = read; b.host_mmu_write_window = write;
            b.host_mmu_physical_page = physical;
        };
        client.attach_lfb = [](void *p, u8 *lfb) {
            auto &d = static_cast<core *>(p)->vga.dispi;
            if (lfb) d.attach_shared_lfb(lfb); else d.detach_shared_lfb();
        };
        client.lfb_available = [](void *p) { return !static_cast<core *>(p)->vga.dispi.lfb_empty(); };
        client.fault = [](void *p, u32 linear, bool write, const u64 *gprs, u64 pc,
                          const u64 *simd, u64 *resume, bool overrun,
                          const u64 *host_flags, const void *host_fxsave) {
            return static_cast<core *>(p)->host_mmu_fault(linear, write, gprs, pc, simd, resume, overrun,
                                                          host_flags, host_fxsave);
        };
#if defined(PC_PARA_VIEWS)
        X86::host_zero_base = false;
#endif
        if (!X86::host_mmu::setup(client, RAM, RAM_size, &shared_ram, &read_window,
                            &write_window, &physical_page)) {
            fprintf(stderr, "[pc-hostmmu] fatal: mandatory resident backend setup failed\n");
            std::abort();
        }
        page_aligned_ram::release(RAM);
        RAM = shared_ram;
        host_mmu_window = read_window;
        host_mmu_write_window = write_window;
        host_mmu_physical_page = physical_page;
        host_mmu_enabled = true;
        cpu.visit([](auto &selected) {
            selected.host_mmu_hole_first_page = 0xA0000u >> 12;
            selected.host_mmu_hole_end_page = 0x100000u >> 12;
        });
        cpu.set_host_mmu(read_window, write_window, physical_page,
                         X86::host_mmu::mapping_flags(), X86::host_mmu::pte_addresses(),
                         X86::host_mmu::translation_permissions(),
                         [](void *) { X86::host_mmu::flush(); },
                         [](void *, u32 linear) { X86::host_mmu::invalidate(linear); },
                         [](void *, u32 physical, bool before) {
                             X86::host_mmu::prepare_internal_write(physical, before);
                         },
                         [](void *, u32 physical_page) {
                             X86::host_mmu::protect_code_page(physical_page);
                         },
                         [](void *, u32 structure_physical, u32 code_physical_page) {
                             return X86::host_mmu::watch_fetch_a_page(
                                 structure_physical, code_physical_page);
                         },
                         [](void *ptr, u32 linear, u32 physical, bool write) {
                             return static_cast<core *>(ptr)->host_mmu_prepare_alias(
                                 linear, physical, write);
                         }
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
                         , [](void *, u8 bank, u32 linear, u32 physical,
                              void *entry, void *fallback, void *validation,
                              u32 byte_span, u32 *owner_version, u8 *owner_rearm,
                              const X86::host_dispatch_source_span *sources, u32 source_count,
                              X86::host_dispatch_validation_chain *validations) {
                             return X86::host_mmu::host_dispatch_publish_sources(
                                 bank, linear, physical, entry, fallback,
                                 validation, byte_span, owner_version, owner_rearm,
                                 sources, source_count, validations);
                         },
                         [](void *, u32 physical_page) {
                             X86::host_mmu::host_dispatch_invalidate(physical_page);
                         },
                         [](void *, u32 physical, u32 size, u32 version, u8 phase) {
                             X86::host_mmu::host_dispatch_code_write(
                                 physical, size, version, phase);
                         },
                         [](void *, u8 bank) {
                             return X86::host_mmu::host_dispatch_invalidate_bank(bank);
                         },
                         [](void *) { X86::host_mmu::host_dispatch_invalidate_all(); },
                         [](void *) { X86::host_mmu::host_dispatch_reset(); }
#endif
                         , [](void *) { X86::host_mmu::flush_all(); });
        cpu.visit([](auto &selected) {
            selected.host_mmu_table_refs = X86::host_mmu::page_table_refs();
            selected.host_mmu_fetch_a = X86::host_mmu::fetch_a_pages();
        });
        refresh_fast_ram();
        return;
    }

    auto *linear_ram = static_cast<u8 *>(page_aligned_ram::allocate(RAM_size));
    if (!linear_ram) return;
    for (u32 page = 0; page < (RAM_size >> 12); page++)
        memcpy(linear_ram + (page << 12), ram_at(page << 12), 4096);
    cpu.set_host_mmu(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                     nullptr, nullptr, nullptr,
                     nullptr, nullptr, nullptr
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
                     , nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
#endif
                     );
    cpu.visit([](auto &selected) {
        selected.host_mmu_table_refs = nullptr;
        selected.host_mmu_fetch_a = nullptr;
    });
    X86::host_mmu::teardown();
    RAM = linear_ram;
    host_mmu_window = nullptr;
    host_mmu_write_window = nullptr;
    host_mmu_physical_page = nullptr;
    host_mmu_enabled = false;
    refresh_fast_ram();
}

bool core::host_mmu_prepare_alias(u32 linear, u32 physical, bool write) {
    return X86::host_mmu::prepare_alias(cpu,
        {fast_ram_a20 ? RAM_size : std::min<u32>(RAM_size, 0xA0000u),
         DISPI::LFB_BASE, DISPI::LFB_SIZE, !vga.dispi.lfb_empty(), true},
        linear, physical, write);
}

bool core::host_mmu_fault(u32 linear, bool write, const u64 *host_gprs, u64 host_pc,
                          const u64 *host_vregs, u64 *resume_pc, bool aperture_overrun, const u64 *host_flags,
                          const void *host_fxsave) {
    return X86::host_mmu::repair_fault(cpu,
        {fast_ram_a20 ? RAM_size : std::min<u32>(RAM_size, 0xA0000u),
         DISPI::LFB_BASE, DISPI::LFB_SIZE, !vga.dispi.lfb_empty(), true},
        linear, write, host_gprs, host_pc, host_vregs, resume_pc, aperture_overrun,
        host_flags, host_fxsave);
}

core::el1_read_page_result core::el1_native_read_fault(
    u32 linear, bool write, const u64 *host_gprs, u64 host_pc, const u64 *host_vregs) {
    el1_read_page_result out{};
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    cpu.visit([host_gprs, host_pc, linear, write, host_vregs](auto &selected_cpu) {
        selected_cpu.host_mmu_fault_publish_pins(host_gprs, host_pc, linear, write, host_vregs);
    });
#else
    return out;
#endif
    if (write) return out;
    const auto walk = cpu.visit([linear](auto &selected_cpu) {
        return selected_cpu.el1_prepare_read_page(linear);
    });
    if (!walk.mapped) {
        out.action = el1_read_page_result::kind::reflect;
        out.fault_error = walk.fault_error;
        return out;
    }
    const u32 physical = walk.physical_page;
    if (physical >= RAM_size ||
        (physical < 0x100000u && physical >= 0xA0000u))
        return out;
    out.action = el1_read_page_result::kind::map;
    out.physical_page = physical;
    out.host_page = ram_at(physical);
    return out;
}

void core::el1_native_read_resume() {
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    cpu.visit([](auto &selected_cpu) { selected_cpu.host_mmu_fault_resume_pins(); });
#endif
}

[[noreturn]] void core::el1_native_reflect_fault(u32 linear, u32 error) {
    cpu.visit([linear, error](auto &selected_cpu) -> void {
        selected_cpu.el1_reflect_page_fault(linear, error);
    });
    __builtin_unreachable();
}

void core::refresh_fast_ram() {
    assert(page_aligned_ram::aligned(RAM));
    // A20 off wraps every address at the 1MB boundary. The mask only ever clears bit 20, so it
    // cannot affect conventional memory.
    const bool changed = fast_ram_a20 != a20_enabled();
    fast_ram_a20 = a20_enabled();
    const u32 limit = fast_ram_a20 ? RAM_size : std::min<u32>(RAM_size, 0xA0000u);
    cpu.set_fast_ram(RAM, (RAM && !fastmem_forced_off) ? limit : 0u);
    if (changed) cpu.visit([](auto &c) { c.physical_decode_changed(); });
}

void core::option_changed(const char *key, i32 value)
{
    if (strcmp(key, "x86_interp_mode") == 0 || strcmp(key, "x86_cached_interp") == 0) {
        if (value < 1 && cpu.visit([](auto &selected) {
                return std::remove_reference_t<decltype(selected)>::hot_slow;
            })) {
            fprintf(stderr, "[pc] HOT/SLOW requires cached execution; ignoring interpreter mode\n");
            value = 1;
        }
        virtual_blocks_enabled = value >= 1;
        cpu.visit([value](auto &selected_cpu) { selected_cpu.set_native_enabled(value >= 2); });
    }
    else if (strcmp(key, "pc_timing") == 0) {
        if (value >= 0 && value <= 2) timing_request.store(value, std::memory_order_release);
    }
    else if (strcmp(key, "x86_jit_async") == 0)
        cpu.visit([value](auto &selected_cpu) { selected_cpu.set_native_async(value != 0); });
    else if (strcmp(key, "pc_fast_sse") == 0)
        sse_exact_request.store(value == 0, std::memory_order_release);
    else if (strcmp(key, "x87_mode") == 0) {
        cpu.visit([value](auto &selected_cpu) {
            u8 mode = static_cast<u8>(value);
#if defined(EMUSYNE_X64_PARA)
            if constexpr (std::decay_t<decltype(selected_cpu)>::traits::native_tier)
                mode = X87::core::DIRECT_HARDWARE;
#endif
            selected_cpu.set_x87_mode(mode);
        });
    }
    else if (strcmp(key, "x87_native_precision") == 0) {
        cpu.visit([value](auto &selected_cpu) {
            selected_cpu.set_x87_native_precision(static_cast<u8>(value));
        });
    }
    else if (strcmp(key, "x87_note_publication") == 0) {
        if (value != X87::core::NOTE_PACKED && value != X87::core::NOTE_NONE) {
            fprintf(stderr, "invalid x87_note_publication option value %d\n", value);
            abort();
        }
        cpu.visit([value](auto &selected_cpu) {
            selected_cpu.set_x87_note_publication(static_cast<u8>(value));
        });
    }
}

void core::reset()
{
    scheduler.clear();
    ev_ata_id = 0;
    ev_ide_dma_id = 0;
    ev_ide_dma_live = false;
    ev_bx6_smbus_id = 0;
    ev_cpu_boundary_live = false;
    ev_cpu_boundary_irq_check = false;
    ev_mouse_report_live = false;
    glide_swap_stall = false;
    opl_timer_cancel(0);
    opl_timer_cancel(1);
    ev_irq0_id = 0;
    cpu.reset();
    refresh_fast_ram();
    clock.reset();
    dynamic_service.tsc_carry = 0; // RESET zeroes the TSC
    dynamic_service.idle_cycles = 0;
    dynamic_service.pacer.frames = 0;
    if (dynamic_clock_governor.enabled)
        cpu.visit([this](auto &cpu) { cpu.set_timestamp_rate(clock.cpu_hz / 1'000'000); });
    if (dynamic_clock_governor.enabled) {
        dynamic_clock_governor.control.reset();
        dynamic_clock_governor.frame_work_started = {};
    }
    vga.reset();
    set_display_size(720, 400, false);
    pic[0].reset();
    pic[1].reset();
    pit.reset();
    kbc.reset();
    cmos.reset();
    com1.reset();
    dma[0].reset();
    dma[1].reset();
    io.a20_port92 = false;
    io.port61 = 0;
    guest_power_off = false;
    shutdown_match = 0;
    std::fill(std::begin(io.pit_phase), std::end(io.pit_phase), 0);
    std::fill(std::begin(io.pit_last), std::end(io.pit_last), 0);
    io.pci_config_addr = 0;
    io.pci_ide_command = 0x0005;
    for (auto &bm : io.ide_bm) bm = {};
    io.ide_dma_ready = 0;
    if (board == board_kind::bx6) {
        bx6.reset(RAM_size);
        if (agp_card) agp_card->reset();
        io.pci_ide_command = 0; // PIIX4E IDE function command reset value
        io.pci_ide_bar4 = 1;
        std::fill(std::begin(io.pci_ide_idetim), std::end(io.pci_ide_idetim), 0);
        std::fill(std::begin(io.pci_pam), std::end(io.pci_pam), 0);
        std::fill(std::begin(io.pci_pirq), std::end(io.pci_pirq), 0x80);
    }
    fdc.reset();
    fdc.media = &floppy_disc;
    ata.reset();
    opl3.reset();
    sb16_reset();
    glide_reset();
    if (!ata.present()) {
        const at_disk_type &disk = pick_disk_type();
        hdd_image.assign(static_cast<size_t>(disk.cyls) * disk.heads * disk.spt * 512, 0);
        ata.image = hdd_image.data();
        ata.image_size = hdd_image.size();
    }
    configure_disk_geometry();
    ata.media_timing.reset((ata.resident ? ata.resident->size() : ata.image_size) / 512);
    if (!floppy_disc.present && !floppy_image.empty())
        floppy_disc.load_img(floppy_image.data(), floppy_image.size());
    schedule_events();
}

void core::set_disk_timing(i32 model) {
    const bool rotating = true;
    const ATA::disk_profile profile = model == 1 ? ATA::disk_5400rpm : ATA::disk_7200rpm;
    if (ata.rotating_timing == rotating && ata.media_timing.profile().rpm == profile.rpm) return;
    ata_cancel_event();
    ide_dma_cancel();
    ata.soft_reset();
    ata.rotating_timing = rotating;
    ata.media_timing.configure(profile);
    ata.media_timing.reset((ata.resident ? ata.resident->size() : ata.image_size) / 512);
}

u32 core::finish_frame()
{
    apply_timing_request();
    apply_sse_exact_request();
    cpu.begin_ctrans_frame();
    drive_activity = 0;
    ensure_cmos_bound();
    sync_rtc_pio();
    shfs_try_hook();
    if (frame_input_mutex) {
        std::lock_guard lock(*frame_input_mutex);
        sample_keyboard();
        sample_mouse();
    } else {
        sample_keyboard();
        sample_mouse();
    }
    if (!ev_frame_live) schedule_events();
    dynamic_resume();
    if (::dbg.do_debug) scheduler.run_til_tag<true, scheduler_execution::bus_cpu_split>(1);
    else scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(1);
    dynamic_suspend();
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_CI_NATIVE_CCALL_PROFILE) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    cpu.sample_ctrans_frame();
#endif
#if defined(PC_MEMORY_TIMING)
    cpu.visit([&](auto &c) { c.memory_timing_frame(clock.master_frame, clock.master_cycles); });
#endif
#if defined(PC_CODE_WRITE_PROFILE)
    cpu.visit([](auto &c) { c.sample_code_write_frame(); });
    X86::host_mmu::sample_frame();
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    static const bool trace_frame_ram = getenv("PC_TRACE_FRAME_RAM") != nullptr;
    const bool have_gate_ram_hash = diagnostic_frame_gate.hash_ram_requested() || trace_frame_ram;
    u64 gate_ram_hash = 1469598103934665603ull;
    if (have_gate_ram_hash) {
        constexpr u64 prime = 1099511628211ull;
        for (u32 page = 0; page < RAM_size; page += 4096) {
            const u8 *bytes = ram_at(page);
            const u32 count = std::min<u32>(4096, RAM_size - page);
            u32 pos = 0;
            for (; pos + sizeof(u64) <= count; pos += sizeof(u64)) {
                u64 word;
                memcpy(&word, bytes + pos, sizeof word);
                gate_ram_hash = (gate_ram_hash ^ word) * prime;
            }
            for (; pos < count; pos++)
                gate_ram_hash = (gate_ram_hash ^ bytes[pos]) * prime;
        }
    }
    cpu.visit([this, gate_ram_hash, have_gate_ram_hash](auto &c) {
        c.trace_frame_boundary(clock.master_frame, clock.master_cycles, gate_ram_hash,
                               have_gate_ram_hash);
    });
    cpu.pause_native_compile_frame();
    diagnostic_frame_gate.wait(clock.master_frame, clock.master_cycles);
#endif
#if PC_NONRAM_CENSUS
    sample_cpu_nonram_frame();
#endif
#if defined(EMUSYNE_X64_PARA)
    static FILE *segment_file = [] {
        const char *path = getenv("PC_SEGMENT_FRAME_CSV");
        FILE *file = path && path[0] ? fopen(path, "w") : nullptr;
        if (file) fputs("frame,master,cr3,eip,cpl,segment,selector,base,limit,valid,ed,db,wr,flat,flat_write\n", file);
        return file;
    }();
    if (segment_file) [[unlikely]] {
        cpu.visit([&](const auto &c) {
            const u32 selectors[]{c.regs.ES, c.regs.CS, c.regs.SS, c.regs.DS, c.regs.FS, c.regs.GS};
            static constexpr const char *names[]{"es", "cs", "ss", "ds", "fs", "gs"};
            for (u32 n = 0; n < 6; ++n) {
                const auto &s = c.segd[n];
                fprintf(segment_file, "%llu,%llu,%08x,%08x,%u,%s,%04x,%08x,%08x,%u,%u,%u,%u,%u,%u\n",
                        static_cast<unsigned long long>(clock.master_frame),
                        static_cast<unsigned long long>(clock.master_cycles),
                        c.regs.CR3, c.regs.EIP, u32(c.regs.F.VM ? 3 : c.segd[X86::SEG_CS].pl), names[n], selectors[n], s.base, s.limit,
                        u32(s.valid), u32(s.ed), u32(s.db), u32(s.wr),
                        u32(s.flat), u32(s.flat_write));
            }
        });
        fflush(segment_file);
    }
#endif
    return pios.display.display.active_draw_buffer;
}

void core::reset_host_mmu_profile() {
    X86::host_mmu::reset_profile();
}

u32 core::finish_scanline()
{
    if (!ev_frame_live) schedule_events();
    scheduler.only_add_abs_w_tag(static_cast<i64>(clock.master_cycles + clock.cycles_per_line),
                                 0, this, &ev_noop, &ev_line_live, 2);
    dynamic_resume();
    if (::dbg.do_debug) scheduler.run_til_tag<true, scheduler_execution::bus_cpu_split>(2);
    else scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(2);
    dynamic_suspend();
    clock.crt.vpos = static_cast<u32>((clock.master_cycles - clock.line_start_cycle) / clock.cycles_per_line)
                     % clock.lines_per_frame;
    return 0;
}

u32 core::step_master(u32 howmany)
{
    if (!ev_frame_live) schedule_events();
    scheduler.only_add_abs_w_tag(static_cast<i64>(clock.master_cycles + howmany),
                                 0, this, &ev_noop, &ev_step_live, 3);
    dynamic_resume();
    if (::dbg.do_debug) scheduler.run_til_tag<true, scheduler_execution::bus_cpu_split>(3);
    else scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(3);
    dynamic_suspend();
    return 0;
}

void core::save_state(serialized_state &) {}

void core::load_state(serialized_state &, deserialize_ret &ret)
{
    ret.success = 0;
}

} // namespace PC
