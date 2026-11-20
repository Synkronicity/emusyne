// The DAFB is a linear framebuffer: the whole visible frame already sits in VRAM.
#include <cstdio>
#include <cstring>

#include "helpers/buf.h"
#include "quadra_bus.h"

namespace macquadra {

// The internal hard disk at SCSI ID 0 and a CD-ROM at ID 3.
static bool quadra_scsi_insert(jsm_system *jsm, multi_file_set &mfs, u32 id, bool cd)
{
    if (mfs.files.empty() && !(cd && (mfs.has_disc_image || !mfs.disc_toc.empty()))) return false;
    auto &target = static_cast<core *>(jsm)->scsi.targets[id];
    target.ident = SCSI::personality::apple; // Apple's driver adopts only drives it recognizes
    bool ok;
    char full[600];
    if (cd) {
        snprintf(full, sizeof(full), "%s", mfs.files.empty() ? "<disc image>" : mfs.files[0].name);
        ok = target.open_disc(mfs);
    } else {
        snprintf(full, sizeof(full), "%s/%s", mfs.files[0].path, mfs.files[0].name);
        ok = target.open(full, false, mfs.files[0].file_offset, mfs.files[0].file_size);
    }
    printf("quadra: SCSI %s id%u %s -> %s\n", cd ? "CD" : "HD", id, full, ok ? "attached" : "FAILED");
    return ok;
}
static void quadra_hd_insert(jsm_system *jsm, physical_io_device &pio, multi_file_set &mfs)
{
    pio.disc_drive.media_present = quadra_scsi_insert(jsm, mfs, 0, false);
}
static void quadra_hd_eject(jsm_system *jsm) { static_cast<core *>(jsm)->scsi.targets[0].close(); }
static void quadra_cd_insert(jsm_system *jsm, physical_io_device &pio, multi_file_set &mfs)
{
    pio.disc_drive.media_present = quadra_scsi_insert(jsm, mfs, 3, true);
}
static void quadra_cd_eject(jsm_system *jsm) { static_cast<core *>(jsm)->scsi.targets[3].close(); }

// SWIM floppy: disk_switched is the drive's media-change latch; the .Sony driver polls it,
// sense reg 3, to notice an insertion.
static void quadra_floppy_insert(jsm_system *jsm, physical_io_device &, multi_file_set &mfs)
{
    auto *c = static_cast<core *>(jsm);
    floppy::mac::DISC &d = c->iwm.my_disks.emplace_back();
    if (!d.load(mfs.files[0].name, mfs.files[0].buf)) {
        c->iwm.my_disks.pop_back();
        printf("quadra: floppy %s -> unrecognized image\n", mfs.files[0].name);
        return;
    }
    c->iwm.drive[0].disc = &d;
    // Insertion raises the change flag.
    c->iwm.drive[0].disk_switched = 1;
    c->iwm.drive[0].mfm = true; // SuperDrive powers up in MFM; the driver switches it to GCR
    c->iwm.drive[0].setup_track();
    printf("quadra: floppy %s -> inserted\n", mfs.files[0].name);
}
static void quadra_floppy_eject(jsm_system *jsm)
{
    auto *c = static_cast<core *>(jsm);
    c->iwm.drive[0].disc = nullptr;
    c->iwm.drive[0].disk_switched = 1;
}

static constexpr u32 FB_MAX_W = 640, FB_MAX_H = 480;

bool core::initialize_chassis(physical_io_device &pio)
{
    pio.init(HID_CHASSIS, true, true, true, true);
    HID_digital_button *pb = &pio.chassis.digital_buttons.emplace_back();
    snprintf(pb->name, sizeof(pb->name), "Power");
    pb->state = 1;
    pb->common_id = DBCID_ch_power;
    chassis_ptr.bind(pio);
    return true;
}

bool core::initialize_hard_disk(physical_io_device &pio)
{
    pio.init(HID_DISC_DRIVE, true, true, true, false);
    pio.disc_drive.mechanism = DDM_generic_attach;
    pio.disc_drive.insert_disc = &quadra_hd_insert;
    pio.disc_drive.remove_disc = &quadra_hd_eject;
    hd_drive_ptr.bind(pio);
    return true;
}

bool core::initialize_optical_drive(physical_io_device &pio)
{
    pio.init(HID_DISC_DRIVE, true, true, true, false);
    pio.disc_drive.mechanism = DDM_slot_load;
    pio.disc_drive.insert_disc = &quadra_cd_insert;
    pio.disc_drive.remove_disc = &quadra_cd_eject;
    cd_drive_ptr.bind(pio);
    return true;
}

bool core::initialize_floppy_drive(physical_io_device &pio)
{
    pio.init(HID_DISC_DRIVE, true, true, true, false);
    pio.disc_drive.mechanism = DDM_floppy;
    pio.disc_drive.insert_disc = &quadra_floppy_insert;
    pio.disc_drive.remove_disc = &quadra_floppy_eject;
    floppy_drive_ptr.bind(pio);
    return true;
}

bool core::initialize_display(physical_io_device &pio)
{
    pio.init(HID_DISPLAY, true, true, false, true);
    JSM_DISPLAY &dsp = pio.display;
    dsp.kind = jsm::CRT;
    dsp.enabled = true;
    // DAFB 640x480, the Mac 13" mode the ROM programs: 864x525 dots at 30.24MHz.
    dsp.fps = 30240000.0 / (864.0 * 525.0); // 66.67Hz
    dsp.pixelometry.cols.left_hblank = 0;
    dsp.pixelometry.cols.visible = FB_MAX_W;
    dsp.pixelometry.cols.max_visible = FB_MAX_W;
    dsp.pixelometry.cols.right_hblank = 0;
    dsp.pixelometry.rows.top_vblank = 0;
    dsp.pixelometry.rows.visible = FB_MAX_H;
    dsp.pixelometry.rows.max_visible = FB_MAX_H;
    dsp.pixelometry.rows.bottom_vblank = 0;
    dsp.geometry.physical_aspect_ratio.width = FB_MAX_W;
    dsp.geometry.physical_aspect_ratio.height = FB_MAX_H;
    dsp.allocate_output(0, FB_MAX_W * FB_MAX_H);
    dsp.allocate_output(1, FB_MAX_W * FB_MAX_H);
    dsp.cur_output_width = FB_MAX_W;
    dsp.cur_output_height = FB_MAX_H;
    dsp.cur_output_bpp = 1;
    display_ptr.bind(pio);
    crt = &dsp;
    return true;
}

void core::dafb_scanout()
{
    if (!crt) return;
    const u32 bpp = dafb.fb_depth ? dafb.fb_depth : 1;
    // Swatch timing: hres = HFP-HAL, vres = (VFP-VAL)/2, the vertical params are in half-lines.
    u32 w = dafb.fb_width, h = dafb.fb_height;
    if (dafb.hparams[8] > dafb.hparams[7]) w = dafb.hparams[8] - dafb.hparams[7]; // HFP - HAL
    if (dafb.vparams[5] > dafb.vparams[4]) h = (dafb.vparams[5] - dafb.vparams[4]) >> 1; // (VFP-VAL)/2
    if (w == 0 || w > FB_MAX_W) w = FB_MAX_W;
    if (h == 0 || h > FB_MAX_H) h = FB_MAX_H;
    const u32 packed = (w * bpp + 7) >> 3;
    const u32 stride = dafb.fb_stride ? dafb.fb_stride : packed;
    const u32 buf = crt->active_draw_buffer;
    auto *out = static_cast<u8 *>(crt->output[buf]);
    if (!out) return;
    const size_t cap = crt->output_size[buf];
    const u32 vmask = static_cast<u32>(VRAM.size()) - 1;
    for (u32 y = 0; y < h; y++) {
        const size_t orow = static_cast<size_t>(y) * packed;
        const u32 src = dafb.fb_base + y * stride;
        for (u32 xb = 0; xb < packed; xb++) {
            const size_t oi = orow + xb;
            if (oi >= cap) { y = h; break; }
            out[oi] = VRAM[(src + xb) & vmask];
        }
    }
    crt->cur_output_width = w;
    crt->cur_output_height = h;
    crt->cur_output_bpp = bpp;
    memcpy(crt->clut, dafb.clut, sizeof(crt->clut));
    crt->active_draw_buffer ^= 1;
}

} // namespace macquadra
