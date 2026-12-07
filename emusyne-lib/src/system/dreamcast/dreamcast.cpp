// chu chu rocket
// AICA stub
// It'll try to read the 32-bit word @ 0x8000F8 and expect it to have the value 0x43455845, it just hangs if that address contains anything else

#include <cassert>

#include "dreamcast.h"
#include "dc_bus.h"
#include "system/dreamcast/dc_diag.h"
#include "helpers/elf_helpers.h"
#include "helpers/multisize_memaccess.h"
#include "helpers/hardware_session.h"


#define IP_BIN

#define JITTER 448

jsm_system *DC_new()
{
    return new DREAMCAST::core();
}

void DC_delete(jsm_system *sys) {
    delete sys;
}

#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS || DC_ARM_INS
namespace DREAMCAST::AICA { extern u64 g_aica_arm_ins; }
#endif

extern u32 (*gdb_va_translate)(void *ctx, u32 va);
extern void *gdb_va_translate_ctx;

namespace DREAMCAST {

void core::enable_tracing()
{
    assert(1 == 0);
}

void core::disable_tracing()
{
    assert(1 == 0);
}

void core::play()
{
    // Runs at every resume. The flash syscfg rewrite (fixup) is left to reset and store binding: here it
    // would erase the USER partition under a running guest.
    holly.cur_output = static_cast<u32 *>(holly.display->output[0]);
    flash.ensure_bound();
    rtc.sync();
}

void core::pause()
{

}

void core::stop()
{
    holly.copy_fb();
}

void core::get_framevars(framevars &out)
{
    out.master_cycle = master_cycles;
    out.master_frame = holly.master_frame;
    out.last_used_buffer = holly.display->active_draw_buffer;
    out.executed_instructions = cpu.retired_instr;
}

static void cdda_mix_trampoline(void *ctx, i32 &left, i32 &right) {
    static_cast<GDROM::DRIVE *>(ctx)->mix_cdda(left, right);
}

void core::reset()
{
    cpu.reset();
    ::gdb_va_translate = [](void *ctx, u32 va) -> u32 { return static_cast<SH4::core *>(ctx)->translate_debug(va); };
    ::gdb_va_translate_ctx = &cpu;
    aica.reset();
    holly.reset();
    gdrom.reset();
    g2.reset();
    aica.cdda_ctx = &gdrom;
    aica.cdda_mix = &cdda_mix_trampoline;
    rtc.sync_aica();
    scheduler.clear();
    master_cycles = 0;

    flash.ensure_bound();
    rtc.sync();
    flash.fixup();

    schedule_frame(0, true);

    if (sideloaded.has) {
        do_sideload();
    }
}


void core::new_frame()
{
    holly.master_frame++;
    holly.new_frame();
    maple.per_frame();
}

enum frame_events {
    evt_EMPTY = 0,
    evt_FRAME_START,
    evt_VBLANK_IN,
    evt_VBLANK_OUT,
    evt_FRAME_END,
};

void core::vblank(u64 clk, bool status) {
    if (status) holly.vblank_in();
    else holly.vblank_out();
}

void core::hblank(u64 clk, bool status) {

}


static void vblank(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
    th->vblank(clock - jitter, key);
}

static void hblank(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
    th->hblank(clock - jitter, key);
}

void do_next_scheduled_frame(void *bound_ptr, u64 key, u64 current_clock, u32 jitter)
{
    auto *th = static_cast<core *>(bound_ptr);
    th->holly.end_frame();
    th->schedule_frame(current_clock - jitter, false);
}


void core::schedule_frame(u64 start_clock, bool is_first)
{
    if (!is_first) {
        new_frame();
    }
    else {
        holly.recalc_frame_timing();
        aica.schedule_first();
    }

    i64 cur_clock = start_clock;

    holly.schedule_frame(&DREAMCAST::vblank, cur_clock);

    scheduler.only_add_abs_w_tag(start_clock + holly.timing.cycles_per_frame, 0, this, &do_next_scheduled_frame, nullptr, 1);
}

u32 core::finish_frame()
{
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS
    u64 dbg_sh4_before = master_cycles;
    u64 dbg_arm_before = AICA::g_aica_arm_ins;
#endif
    flash.ensure_bound();
    rtc.sync();
    aica.compile_dsp_if_pending();
    // MoltenVK/Metal flips FTZ.
    cpu.regs.FPSCR_set(cpu.regs.FPSCR_get());
    cpu.select_debug_handlers(::dbg.do_debug);
    if (::dbg.do_debug) scheduler.run_til_tag<true>(1);
    else scheduler.run_til_tag<false>(1);
#if DC_DUMPRAM || DC_HASHLOG || DC_HASHCHK
    log_frame_ram();
#endif
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS
    frame_stats(dbg_sh4_before, dbg_arm_before);
#endif
    return 0;
}

u32 core::finish_scanline()
{
    assert(1 == 0);
    return 0;
}

u32 core::step_master(u32 howmany)
{
    if (!bios_ok) return 0;
    cpu.select_debug_handlers(::dbg.do_debug);
    scheduler.run_for_cycles(howmany);
    holly.copy_fb();
    return 0;
}

void core::load_BIOS(multi_file_set &mfs)
{
    u32 found = 0;
    for (u32 i = 0; i < mfs.files.size(); i++) {
        read_file_buf *rfb = &mfs.files[i];
        if (!strcmp(rfb->name, "dc_boot.bin")) {
            BIOS.copy_from_buf(rfb->buf);
            found++;
        }
        else if (!strcmp(rfb->name, "dc_flash.bin")) {
            flash.buf.copy_from_buf(rfb->buf);
            persistent_store &store = pios.flash.nvram.store;
            store.init_data = flash.buf.ptr;
            store.init_data_size = flash.buf.sz;
            found++;
        }
        else {
            printf("\n UNKNOWN FILE? %s", rfb->name);
        }
    }
    bios_ok = (found == 2);
    if (!bios_ok) {
        // The SH4 reset vector 0xA0000000 lives in the BIOS ROM.
        printf("\n[dreamcast] BIOS not loaded (need dc_boot.bin + dc_flash.bin in the configured BIOS dir);"
               " the machine will not run. Configure the Dreamcast BIOS directory.");
        fflush(stdout);
    }
}

static void DCIO_close_drive(jsm_system *ptr) { static_cast<core *>(ptr)->gdrom.close_drive(); }
static void DCIO_open_drive(jsm_system *ptr) { static_cast<core *>(ptr)->gdrom.open_drive(); }
static void DCIO_remove_disc(jsm_system *ptr) { static_cast<core *>(ptr)->gdrom.remove_disc(); }

static void DCIO_insert_disc(jsm_system *ptr, physical_io_device &pio, multi_file_set &mfs)
{
    printf("\nJSM INSERT DISC");
    auto *th = static_cast<core *>(ptr);
    th->gdrom.insert_disc(mfs);
}

static void DCIO_load_program(jsm_system *system, multi_file_set &mfs, physical_io_device &) {
    static_cast<core *>(system)->sideload(mfs);
}

static void setup_crt(JSM_DISPLAY *display)
{
    display->kind = jsm::CRT;
    display->enabled = true;

    display->fps = 59.94;

    display->pixelometry.cols.left_hblank = 0;
    display->pixelometry.cols.right_hblank = 168;
    display->pixelometry.cols.visible = 640;
    display->pixelometry.cols.max_visible = 640;
    display->pixelometry.offset.x = 0;

    display->pixelometry.rows.top_vblank = 0;
    display->pixelometry.rows.visible = 480;
    display->pixelometry.rows.max_visible = 480;
    display->pixelometry.rows.bottom_vblank = 48;
    display->pixelometry.offset.y = 0;

    display->geometry.physical_aspect_ratio.width = 4;
    display->geometry.physical_aspect_ratio.height = 3;

    display->pixelometry.overscan.left = display->pixelometry.overscan.right = display->pixelometry.overscan.top = display->pixelometry.overscan.bottom = 0;
}

void core::describe_io()
{
    if (described_inputs) return;
    described_inputs = true;

    pios.chassis.init(HID_CHASSIS, true, true, true, true);
    HID_digital_button *b = &pios.chassis.chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;

    b = &pios.chassis.chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_reset;
    snprintf(b->name, sizeof(b->name), "Reset");
    b->state = 0;

    pios.optical_drive.init(HID_DISC_DRIVE, true, true, true, false);
    pios.optical_drive.disc_drive.mechanism = DDM_tray;
    pios.optical_drive.disc_drive.insert_disc = &DCIO_insert_disc;
    pios.optical_drive.disc_drive.remove_disc = &DCIO_remove_disc;
    pios.optical_drive.disc_drive.open_drive = &DCIO_open_drive;
    pios.optical_drive.disc_drive.close_drive = &DCIO_close_drive;

    pios.program_loader.init(HID_CART_PORT, true, true, true, false);
    pios.program_loader.cartridge_port.load_cart = &DCIO_load_program;

    pios.display.init(HID_DISPLAY, true, true, false, true);
    setup_crt(&pios.display.display);
    pios.display.display.allocate_output(0, 640 * 480 * 4);
    pios.display.display.allocate_output(1, 640 * 480 * 4);
    pios.display.display.output_debug_metadata[0] = nullptr;
    pios.display.display.output_debug_metadata[1] = nullptr;
    pios.display.display.active_draw_buffer = 0;
    holly.cur_output = static_cast<u32 *>(pios.display.display.output[0]);
    holly.display = &pios.display.display;

    pios.flash.init(HID_NVRAM, 1, 1, 0, 0);
    snprintf(pios.flash.nvram.label, sizeof(pios.flash.nvram.label), "system flash");
    persistent_store &store = pios.flash.nvram.store;
    store.requested_size = 128 * 1024;
    store.fill_value = 0xFF;
    store.persistent = true;
    store.ready_to_use = false;
    snprintf(store.ext, sizeof(store.ext), "flash");

    pios.rtc.init(HID_RTC, 1, 1, 0, 0);
    pios.rtc.rtc.present = true;
    pios.rtc.rtc.has_date = true;
    snprintf(pios.rtc.rtc.label, sizeof(pios.rtc.rtc.label), "AICA RTC");

    setup_audio();
}

bool core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    hardware_catalog &catalog = get_hardware_catalog();
    for (MAPLE::PORT &port : maple.ports) {
        port.device_kind = MAPLE::DK_NONE;
        port.device_ptr = nullptr;
        port.read_device = nullptr;
        port.write_device = nullptr;
        port.per_frame_device = nullptr;
    }

    const device_type_description *controller_type = catalog.find_device_type({"dreamcast.controller"});
    const device_type_description *vmu_type = catalog.find_device_type({"dreamcast.vmu"});
    if (!controller_type || !vmu_type) {
        error.kind = SEK_unknown_device_type;
        error.item_id = !controller_type ? "dreamcast.controller" : "dreamcast.vmu";
        error.message = "Dreamcast peripheral type is not registered";
        return false;
    }
    device_instance *controller_instances[4]{};
    static constexpr const char *maple_ports[]{
        "maple.a",
        "maple.b",
        "maple.c",
        "maple.d",
    };
    for (u32 port = 0; port < 4; port++) {
        controller_instances[port] = session.create_independent_device(*controller_type, 0, error);
        if (!controller_instances[port] ||
            !session.attach(root_device_id, {maple_ports[port]}, controller_instances[port]->id, {"maple"}, DR_attached,
                error))
            return false;
    }
    for (u32 slot = 0; slot < 2; slot++) {
        device_instance *vmu = session.create_independent_device(*vmu_type, 0, error);
        if (!vmu ||
            !session.attach(controller_instances[0]->id, {slot == 0 ? "expansion.1" : "expansion.2"}, vmu->id,
                {"maple.expansion"}, DR_attached, error))
            return false;
    }

    return true;
}

void core::setup_audio() {
    pios.audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL *chan = &pios.audio.audio_channel;
    chan->sample_rate = 44100;
    chan->left = chan->right = 1;
    chan->num = 2;

    pios.vmu_audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    chan = &pios.vmu_audio.audio_channel;
    chan->sample_rate = 44100;
    chan->left = chan->right = 1;
    chan->num = 2;
    chan->low_pass_filter = 8000;
    chan->mix_volume = 0.40f;
}

void core::set_audio_ring(audio_output_ring *ring) {
    aica.out_ring = ring;
}

void core::audio_rings_ready() {
    aica.out_ring = pios.audio.audio_channel.ring;
    aica.vmu_beep_ring = pios.vmu_audio.audio_channel.ring;
}

}
