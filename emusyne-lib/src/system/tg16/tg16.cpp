#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#include "helpers/hardware_session.h"
#include "helpers/physical_io.h"

#include "tg16.h"
#include "tg16_debugger.h"
#include "tg16_bus.h"
#include "tg16_controllerport.h"

#define TAG_SCANLINE 1
#define TAG_FRAME 2
#define DRAW_CYCLES 1108
#define TG16_SAMPLE 48000

#define JTHIS TG16* this = (TG16*)jsm->ptr
#define JSM 

#define THIS TG16* this

u32 read_trace_huc6280(void *ptr, u32 addr) {
    auto *th = static_cast<TG16::core *>(ptr);
    const u32 physical = th->cpu.regs.MPR[(addr & 0xFFFF) >> 13] | (addr & 0x1FFF);
    return physical >= 0x1FE800 ? th->cpu.internal_read(physical, false)
                              : th->bus_read(physical, th->cpu.pins.D, false);
}

void TG16::core::set_audio_ring(audio_output_ring *ring)
{
    audio.output_ring = ring;
    // TG16 master clock: 21,477,272 Hz NTSC. Declared sample rate: 52,000 Hz.
    // One audio sample every ~413 master clock cycles.
    audio.master_cycles_per_audio_sample = 21477272.0 / 52000.0;
}

void TG16::core::vdc0_update_irqs(void *ptr, bool val)
{
    auto *th = static_cast<TG16::core *>(ptr);
    th->vdc0_irq_line = val;
    th->cpu.regs.IRQR.IRQ1 = th->vdc0_irq_line | th->vdc1_irq_line;
}

void TG16::core::vdc1_update_irqs(void *ptr, bool val)
{
    auto *th = static_cast<TG16::core *>(ptr);
    th->vdc1_irq_line = val;
    th->cpu.regs.IRQR.IRQ1 = th->vdc0_irq_line | th->vdc1_irq_line;
}

events_view &TG16::core::get_events_view()
{
    return dbg.events.view.get().events;
}

jsm_system *TG16_new(jsm::systems kind)
{
    return new TG16::core(kind);
}

static void set_cdrom_irq2(void *ptr, bool val) {
    auto *th = static_cast<TG16::core *>(ptr);
    th->cpu.regs.IRQR.IRQ2 = val ? 1 : 0;
}

TG16::core::core(jsm::systems kind) : cdrom(this) {
    this->kind = kind;
    has.load_BIOS = false;
    has.max_loaded_files = 0;
    has.max_loaded_folders = 0;
    has.save_state = true;
    has.set_audio_ring = true;
    scheduler.max_block_size = 2;
    scheduler.run.ptr = this;

    cpu.read_func = &huc_read_mem;
    cpu.write_func = &huc_write_mem<false>;
    cpu.read_io_func = &huc_read_io;
    cpu.write_io_func = &huc_write_io;
    cpu.read_ptr = cpu.write_ptr = cpu.read_io_ptr = cpu.write_io_ptr = this;
    cpu.vdc_cr_ptr = &vdc0.io.CR.u;
    vdc0.irq.update_func_ptr = this;
    vdc0.irq.update_func = &vdc0_update_irqs;

    is_cd = (kind == jsm::TURBOGRAFX16_CD || kind == jsm::TURBOGRAFX16_ARCADE_CD);
    is_arcade_card = (kind == jsm::TURBOGRAFX16_ARCADE_CD);
    is_sgx = (kind == jsm::SUPERGRAFX);
    vce.sgx = is_sgx;
    vce.vpc = &vpc;
    if (is_sgx) {
        vdc1.irq.update_func_ptr = this;
        vdc1.irq.update_func = &vdc1_update_irqs;
    }
    if (is_cd) {
        has.load_BIOS = true;
        cdrom.set_irq2 = &set_cdrom_irq2;
        cdrom.irq_ptr = this;
        if (is_arcade_card)
            snprintf(label, sizeof(label), "TurboGraFX-16 Arcade CD");
        else
            snprintf(label, sizeof(label), "TurboGraFX-16 CD");
    } else if (is_sgx) {
        snprintf(label, sizeof(label), "SuperGrafx");
    } else {
        snprintf(label, sizeof(label), "TurboGraFX-16");
    }

    jsm_debug_read_trace dt;
    dt.read_trace = &read_trace_huc6280;
    dt.ptr = static_cast<void*>(this);
    cpu.setup_tracing(&dt, &clock.master_cycles, 1);

    jsm.described_inputs = false;
}

void TG16_delete() {
}

static inline float u16_to_float2(u16 val)
{
    assert(val < 47431); // (1F * FF) * 6
    return static_cast<float>(val) / 47500.0f;
}

static inline float ch_to_float(i16 val)
{
    return static_cast<float>(val) / 7906.0f;
}


static inline float u16_to_float(i16 val)
{
    return static_cast<float>(val) / 20000.0f;
}

static inline float i16_to_float(i16 val)
{
    return ((static_cast<float>(static_cast<i32>(val) + 32768) / 65535.0f) * 2.0f) - 1.0f;
}

void TG16::core::sample_psg(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<TG16::core *>(ptr);
    th->audio.cycles++;
    th->audio.next_sample_cycle += th->audio.master_cycles_per_audio_sample;
    th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_sample_cycle), 0, th, &sample_psg, nullptr);
    if (th->audio.output_ring) {
        float l = u16_to_float2(th->cpu.psg.out.l);
        float r = u16_to_float2(th->cpu.psg.out.r);
        th->audio.output_ring->push(l, r);
    }
}

void TG16::core::sample_adpcm(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<TG16::core *>(ptr);
    th->audio.next_adpcm_cycle += th->audio.master_cycles_per_adpcm_sample;
    th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_adpcm_cycle), 0, th, &sample_adpcm, nullptr);
    th->cdrom.tick_adpcm();
}

void TG16::core::sample_cdda(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<TG16::core *>(ptr);
    th->audio.next_cdda_cycle += th->audio.master_cycles_per_cdda_sample;
    th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_cdda_cycle), 0, th, &sample_cdda, nullptr);

    if (!th->cdrom.cdda_ring) return;
    i16 l, r;
    th->cdrom.get_cdda(l, r);
    th->cdrom.cdda_ring->push(static_cast<float>(l) / 32768.0f, static_cast<float>(r) / 32768.0f);
}

void TG16::core::sample_audio_debug_max(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<TG16::core *>(ptr);
    debug_waveform *dw = th->dbg.waveforms_psg.main_cache;
    if (!dw || dw->user.buf_pos >= dw->samples_requested) return;
    u32 a = (th->cpu.psg.out.l + th->cpu.psg.out.r) >> 1;
    static_cast<float *>(dw->buf.ptr)[dw->user.buf_pos] = u16_to_float(a);
    dw->user.buf_pos++;
    th->audio.next_sample_cycle_max += th->audio.master_cycles_per_max_sample;
    th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_sample_cycle_max), 0, th, &sample_audio_debug_max, nullptr);
}

void TG16::core::sample_audio_debug_min(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<TG16::core *>(ptr);
    bool any_remaining = false;
    for (int j = 0; j < 6; j++) {
        debug_waveform *dw = th->dbg.waveforms_psg.chan_cache[j];
        if (dw && dw->user.buf_pos < dw->samples_requested) {
            u16 sv = th->cpu.psg.channels[j].debug_sample();
            static_cast<float *>(dw->buf.ptr)[dw->user.buf_pos] = ch_to_float(sv);
            dw->user.buf_pos++;
            any_remaining = true;
        }
    }
    if (th->is_cd) {
        debug_waveform *dw = th->dbg.waveforms_cd.main_cache;
        if (dw && dw->user.buf_pos < dw->samples_requested) {
            float s = (static_cast<float>(th->cdrom.cdda.last_l) + static_cast<float>(th->cdrom.cdda.last_r)) * 0.5f / 32768.0f;
            static_cast<float *>(dw->buf.ptr)[dw->user.buf_pos] = s;
            dw->user.buf_pos++;
            any_remaining = true;
        }
        debug_waveform *da = th->dbg.waveforms_cd.chan_cache[0];
        if (da && da->user.buf_pos < da->samples_requested) {
            i16 out = static_cast<i16>((th->cdrom.adpcm.current_output - 2048) * 10);
            static_cast<float *>(da->buf.ptr)[da->user.buf_pos] = static_cast<float>(out) / 32768.0f;
            da->user.buf_pos++;
            any_remaining = true;
        }
    }
    if (!any_remaining) return;
    th->audio.next_sample_cycle_min += th->audio.master_cycles_per_min_sample;
    th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_sample_cycle_min), 0, th, &sample_audio_debug_min, nullptr);
}


static void TG16IO_insert_disc(jsm_system *ptr, physical_io_device &pio, multi_file_set &mfs) {
    auto *th = static_cast<TG16::core *>(ptr);
    th->cdrom.insert_disc(mfs);
}

static void TG16IO_remove_disc(jsm_system *ptr) {
    auto *th = static_cast<TG16::core *>(ptr);
    th->cdrom.remove_disc();
}

static u8 tg16_bit_reverse(u8 v)
{
    v = (v >> 4) | (v << 4);
    v = ((v & 0xCC) >> 2) | ((v & 0x33) << 2);
    v = ((v & 0xAA) >> 1) | ((v & 0x55) << 1);
    return v;
}

static u32 tg16_vector_score(const u8 *rom, u64 sz, bool reversed)
{
    if (sz < 0x2000) return 0;
    u32 score = 0;
    u8 rlo = rom[0x1FFE], rhi = rom[0x1FFF];
    if (reversed) { rlo = tg16_bit_reverse(rlo); rhi = tg16_bit_reverse(rhi); }
    u32 reset = rlo | (rhi << 8);
    if (reset >= 0xE000 && reset <= 0xFFFF) {
        u8 op = rom[reset - 0xE000];
        if (reversed) op = tg16_bit_reverse(op);
        if (op == 0x78) score += 100;
    }
    for (u32 off = 0x1FF6; off <= 0x1FFE; off += 2) {
        u8 lo = rom[off], hi = rom[off + 1];
        if (reversed) { lo = tg16_bit_reverse(lo); hi = tg16_bit_reverse(hi); }
        u32 v = lo | (hi << 8);
        if (v >= 0xE000 && v <= 0xFFFF) score++;
    }
    return score;
}

static void TG16IO_load_cart(jsm_system *ptr, multi_file_set& mfs, physical_io_device &whichpio)
{
    if (mfs.files.empty() || !mfs.files[0].buf.ptr || !mfs.files[0].buf.size) return;
    BUF* b = &mfs.files[0].buf;

    auto *th = static_cast<TG16::core *>(ptr);
    u8 *bptr = static_cast<u8 *>(b->ptr);
    u64 sz = b->size;
    if ((sz % 1024) == 512) {
        bptr += 512;
        sz -= 512;
    }

    if (tg16_vector_score(bptr, sz, true) > tg16_vector_score(bptr, sz, false)) {
        for (u64 i = 0; i < sz; i++) bptr[i] = tg16_bit_reverse(bptr[i]);
    }

   th->cart.load_ROM_from_RAM(bptr, sz, whichpio);
   th->reset();
}

static void TG16IO_unload_cart(jsm_system *ptr)
{
}

void TG16::core::setup_crt(JSM_DISPLAY &d)
{
    d.kind = jsm::CRT;
    d.enabled = true;

    d.fps = 21477272.0 / (1364.0 * 262.0);
    // removed: d.fps_override_hint = clock.timing.second.frames;

    d.pixelometry.cols.left_hblank = 16;
    d.pixelometry.cols.visible = HUC6260::CYCLE_PER_LINE;
    d.pixelometry.cols.max_visible = HUC6260::CYCLE_PER_LINE;
    d.pixelometry.cols.right_hblank = 221;
    d.pixelometry.offset.x = 0;

    d.pixelometry.rows.top_vblank = 0;
    d.pixelometry.rows.visible = 242;
    d.pixelometry.rows.max_visible = 242;
    d.pixelometry.rows.bottom_vblank = 20;
    d.pixelometry.offset.y = 0;

    d.geometry.physical_aspect_ratio.width = 4;
    d.geometry.physical_aspect_ratio.height = 3;
    d.geometry.aspect_anchor = DAA_Y;
    d.geometry.native_minimum.width = 320;
    d.geometry.native_minimum.height = 240;

    d.pixelometry.overscan.left = 192;
    d.pixelometry.overscan.right = 45;
    d.pixelometry.overscan.top = d.pixelometry.overscan.bottom = 0;
}

void TG16::core::setup_audio()
{
    physical_io_device *pio = &pios.psg_audio;
    pio->init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL *chan = &pio->audio_channel;
    chan->sample_rate = 52000;
    chan->left = chan->right = 1;
    chan->num = 2;
    chan->low_pass_filter = 24000;

    if (is_cd) {
        pio = &pios.adpcm_audio;
        pio->init(HID_AUDIO_CHANNEL, true, true, false, true);
        chan = &pio->audio_channel;
        chan->sample_rate = 128000;
        chan->left = chan->right = 1;
        chan->num = 2;
        chan->mix_volume = 1.0f;

        pio = &pios.cdda_audio;
        pio->init(HID_AUDIO_CHANNEL, true, true, false, true);
        chan = &pio->audio_channel;
        chan->sample_rate = 44100;
        chan->left = chan->right = 1;
        chan->num = 2;
        chan->mix_volume = 1.0f;
    }
}

void TG16::core::audio_rings_ready()
{
    audio.output_ring = pios.psg_audio.audio_channel.ring;
    if (is_cd) {
        cdrom.adpcm_ring = pios.adpcm_audio.audio_channel.ring;
        cdrom.cdda_ring = pios.cdda_audio.audio_channel.ring;
    }
    if (is_cd) {
        audio.master_cycles_per_cdda_sample = 21477272.0 / 44100.0;
        audio.master_cycles_per_adpcm_sample = 21477272.0 / 128000.0;
    }
}

void TG16::core::describe_io()
{
    if (jsm.described_inputs) return;
    jsm.described_inputs = true;
    physical_io_device *chassis = &pios.chassis;
    chassis->init(HID_CHASSIS, true, true, true, true);
    HID_digital_button* b;

    b = &chassis->chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;

    b = &chassis->chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_reset;
    snprintf(b->name, sizeof(b->name), "Reset");
    b->state = 0;

    if (!is_cd) {
        physical_io_device *d = &pios.cartridge;
        d->init(HID_CART_PORT, true, true, true, true);
        d->cartridge_port.load_cart = &TG16IO_load_cart;
        d->cartridge_port.unload_cart = &TG16IO_unload_cart;
    } else {
        physical_io_device *d = &pios.optical_drive;
        d->init(HID_DISC_DRIVE, true, true, true, false);
        d->disc_drive.mechanism = DDM_slot_load;
        cdrom.pio_ptr.bind(*d);
        cdrom.dd = &d->disc_drive;
        cdrom.dd->insert_disc = &TG16IO_insert_disc;
        cdrom.dd->remove_disc = &TG16IO_remove_disc;

        physical_io_device *bram_pio = &pios.bram;
        bram_pio->init(HID_NVRAM, true, true, true, true);
        snprintf(bram_pio->nvram.label, sizeof(bram_pio->nvram.label), "bram");
        bram_pio->nvram.store.requested_size = 0x800;
        bram_pio->nvram.store.fill_value = 0;
        bram_pio->nvram.store.persistent = true;
        bram_store = &bram_pio->nvram.store;
    }

    physical_io_device *d = &pios.display;
    d->init(HID_DISPLAY, true, true, false, true);
    d->display.allocate_output(0, HUC6260::CYCLE_PER_LINE * 480 * 2);
    d->display.allocate_output(1, HUC6260::CYCLE_PER_LINE * 480 * 2);
    d->display.output_debug_metadata[0] = nullptr;
    d->display.output_debug_metadata[1] = nullptr;
    setup_crt(d->display);
    vce.display_ptr.bind(*d);
    d->display.active_draw_buffer = 0;
    vce.cur_output = static_cast<u16 *>(d->display.output[0]);
    vce.display = &vce.display_ptr.get().display;

    setup_audio();

    vce.display = &vce.display_ptr.get().display;
}

bool TG16::core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    hardware_catalog &catalog = get_hardware_catalog();
    const device_type_description *controller_type = catalog.find_device_type({"tg16.controller.2button"});
    if (!controller_type) {
        error.kind = SEK_unknown_device_type;
        error.item_id = "tg16.controller.2button";
        error.message = "PC Engine peripheral type is not registered";
        return false;
    }

    device_instance *controller = session.create_independent_device(*controller_type, 0, error);
    return controller &&
        session.attach(root_device_id, {"controller"}, controller->id, {"console"}, DR_attached, error);
}

void TG16::core::play()
{
}

void TG16::core::pause()
{
}

void TG16::core::stop()
{
}

#define PSG_CYCLES 6

void TG16::core::schedule_first()
{
    cpu.schedule_first(0);
    vce.schedule_first();
#ifndef FOR_DREAMCAST
    scheduler.only_add_abs(PSG_CYCLES, 0, this, &psg_go, nullptr);
    scheduler.only_add_abs(static_cast<i64>(audio.next_sample_cycle), 0, this, &sample_psg, nullptr);
    if (is_cd) {
        if (audio.next_cdda_cycle == 0)
            audio.next_cdda_cycle = audio.master_cycles_per_cdda_sample;
        scheduler.only_add_abs(static_cast<i64>(audio.next_cdda_cycle), 0, this, &sample_cdda, nullptr);

        if (audio.next_adpcm_cycle == 0)
            audio.next_adpcm_cycle = audio.master_cycles_per_adpcm_sample;
        scheduler.only_add_abs(static_cast<i64>(audio.next_adpcm_cycle), 0, this, &sample_adpcm, nullptr);

        cdrom.reschedule_pending_events();
    }
    // Debug waveform events are armed per-frame in finish_frame() when do_debug is true.
#endif
}

void TG16::core::register_scheduler_callbacks()
{
    scheduler.register_callback(this, &psg_go, &psg_go, nullptr);
    scheduler.register_callback(this, &sample_psg, &sample_psg, nullptr);
    scheduler.register_callback(this, &sample_cdda, &sample_cdda, nullptr);
    scheduler.register_callback(this, &sample_adpcm, &sample_adpcm, nullptr);
    scheduler.register_callback(this, &sample_audio_debug_max, &sample_audio_debug_max, nullptr);
    scheduler.register_callback(this, &sample_audio_debug_min, &sample_audio_debug_min, nullptr);
    cpu.register_scheduler_callbacks();
    vce.register_scheduler_callbacks();
    vdc0.register_scheduler_callbacks();
    vdc1.register_scheduler_callbacks();
    cdrom.register_scheduler_callbacks(scheduler);
}

void TG16::core::psg_go(void *ptr, u64 key, u64 clock, u32 jitter)
{
     auto *th = static_cast<TG16::core *>(ptr);
    u64 cur = clock - jitter;
    th->cpu.psg.cycle();

    th->scheduler.only_add_abs(cur + PSG_CYCLES, 0, th, &psg_go, nullptr);
}

void TG16::core::get_framevars(framevars& out)
{
    out.master_frame = vce.master_frame;
    out.x = 0;
    out.scanline = vce.regs.y - 64;
    out.master_cycle = clock.master_cycles;
}

void TG16::core::reset()
{
    clock.reset();
    cpu.reset();
    vdc0.reset();
    vdc1.reset();
    vpc.reset();
    vce.reset();
    cart.reset();
    if (is_cd) cdrom.reset();
    if (is_arcade_card) arcade.reset();

    scheduler.clear();
    register_scheduler_callbacks();
    schedule_first();
}

void TG16::core::killall() {
    scheduler.clear();
    schedule_first();
}

//#define DO_STATS

void TG16::core::fixup_audio()
{
    if (!dbg.waveforms_psg.main_cache) {
        dbg.waveforms_psg.main_cache = &dbg.waveforms_psg.main.get();
        for (u32 i = 0; i < 6; i++) {
            dbg.waveforms_psg.chan_cache[i] = &dbg.waveforms_psg.chan[i].get();
        }
    }
    if (is_cd && !dbg.waveforms_cd.main_cache) {
        dbg.waveforms_cd.main_cache = &dbg.waveforms_cd.main.get();
        dbg.waveforms_cd.chan_cache[0] = &dbg.waveforms_cd.chan[0].get();
    }
}

u32 TG16::core::finish_frame()
{
    fixup_audio();

    if (::dbg.do_debug && dbg.waveforms_psg.main.vec != nullptr) {
        const u64 now = clock.master_cycles;
        const f32 cyc = vce.regs.cycles_per_frame;

        if (dbg_wf_schedule(dbg.waveforms_psg.main.get(), cyc, now, cpu.psg.ext_enable,
                       audio.master_cycles_per_max_sample, audio.next_sample_cycle_max))
            scheduler.only_add_abs(static_cast<i64>(audio.next_sample_cycle_max), 0, this, &sample_audio_debug_max, nullptr);

        if (dbg_wf_cadence(dbg.waveforms_psg.chan[0].get(), cyc, now,
                           audio.master_cycles_per_min_sample, audio.next_sample_cycle_min))
            scheduler.only_add_abs(static_cast<i64>(audio.next_sample_cycle_min), 0, this, &sample_audio_debug_min, nullptr);

        for (u32 i = 0; i < 6; i++)
            dbg_wf_setup(dbg.waveforms_psg.chan[i].get(), cyc, cpu.psg.channels[i].ext_enable);

        if (is_cd && dbg.waveforms_cd.main.vec != nullptr) {
            dbg.waveforms_cd.main.get().setup(cyc);
            dbg.waveforms_cd.chan[0].get().setup(cyc);
        }
    }

#ifdef TG16_LYCODER2
    dbg.do_debug = 1;
#endif
    select_debug_handlers(::dbg.do_debug);
    if (::dbg.do_debug) scheduler.run_til_tag<true, scheduler_execution::event_only>(TAG_FRAME);
    else scheduler.run_til_tag<false, scheduler_execution::event_only>(TAG_FRAME);
#ifdef TG16_LYCODER2
    dbg_flush();
#endif

    return vce.display->active_draw_buffer;
}

#define MIN(x,y) ((x) < (y) ? (x) : (y))
u32 TG16::core::finish_scanline()
{
    fixup_audio();
    select_debug_handlers(::dbg.do_debug);
    if (::dbg.do_debug) scheduler.run_til_tag<true, scheduler_execution::event_only>(TAG_SCANLINE);
    else scheduler.run_til_tag<false, scheduler_execution::event_only>(TAG_SCANLINE);

    return vce.display->active_draw_buffer;
}

u32 TG16::core::step_master(u32 howmany)
{
    fixup_audio();
    select_debug_handlers(::dbg.do_debug);
    if (::dbg.do_debug) scheduler.run_for_cycles<true, scheduler_execution::event_only>(howmany);
    else scheduler.run_for_cycles<false, scheduler_execution::event_only>(howmany);
    return 0;
}

void TG16::core::load_BIOS(multi_file_set& mfs)
{
    if (!is_cd) { printf("\nTG16 non-CD got a BIOS?"); return; }
    if (mfs.files.empty() || !mfs.files[0].buf.ptr || mfs.files[0].buf.size == 0) {
        printf("\nTG16CD: ERROR - BIOS MFS has no file data! files=%zu", mfs.files.size());
        return;
    }
    BUF *b = &mfs.files[0].buf;
    u8 *ptr = static_cast<u8 *>(b->ptr);
    u64 sz = b->size;
    if (sz > BIOS_MAX) sz = BIOS_MAX;
    memcpy(BIOS, ptr, sz);
    bios_size = static_cast<u32>(sz);
}
