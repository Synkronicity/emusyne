// A title in a package (an Xbox Live Arcade title, a demo) started at power-on, as a disc's is. The package takes the disc's
// place in the frontend: a file the DVD drive is given that is not a disc but such a package is not put in the drive. The
// frontend has put it on the hard drive (xbox360_content::install_content), where the system keeps its titles; the console
// is set to start its dashboard, and as the dashboard comes up XAM is asked to start the title, as the dashboard asks it when
// the player picks one (the guest patch "start of a title on the hard drive", xbox360_patches.cpp). Whom the
// package is licensed for is the system's affair: a title it refuses leaves the dashboard up. (Microsoft's signature on it is
// passed over, for backups that lost it: "package signature" in xbox360_patches.cpp.)
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "helpers/fatx/xbox360_content.h"
#include "helpers/ram_write_log.h"
#include "helpers/test_env.h"
#include "xbox360_bus.h"
#include "xbox360_patches.h"

namespace XBOX360 {

bool core::insert_title(read_file_buf &file) {
    std::vector<u8> head(xbox360_content::PACKAGE_HEADER_BYTES);
    if (file.reference_only) {
        const std::string path = std::string(file.path) + "/" + file.name;
        std::FILE *const f = file.file_size < head.size() ? nullptr : std::fopen(path.c_str(), "rb");
        if (!f) return false;
        const bool whole = std::fread(head.data(), 1, head.size(), f) == head.size();
        std::fclose(f);
        if (!whole) return false;
    } else { // (the header alone, of a package in a zip)
        if (file.buf.size != head.size()) return false;
        std::memcpy(head.data(), file.buf.ptr, head.size());
    }
    xbox360_content::package_header title;
    std::string why;
    if (!xbox360_content::read_package_header(head, title, why) || !xbox360_content::is_title_type(title.content_type)) return false;
    start_title_path = xbox360_content::content_folder(title.title_id, title.content_type) + "/" +
                       xbox360_content::drive_name(title.content_id, title.title_id, file.name);
    for (char &c : start_title_path)
        if (c == '/') c = '\\';
    start_title_path.insert(0, "\\Device\\Harddisk0\\Partition1\\");
    start_title_now = frames ? start_title_step::done : start_title_step::waiting; // (given to a running console: at its next power-on)
    disc_title_id = title.title_id;
    std::fprintf(stderr, "[xbox360] no disc: title %08X in a package (%s), to be started from the hard drive; its licenses: %s\n", title.title_id,
                 file.name, title.licenses.text());
    // The dashboard starts packages Microsoft signed (LIVE, PIRS) alone: XAM's opening for it refuses a console's own (0x81682470),
    // where the opening by path used here does not ask. The same rule is kept: such a title is on the drive, and not started.
    // (XBOX360_START_CON=1: started all the same, for a test's package, which no one but a console here can sign.)
    if (const char *con = test_env("XBOX360_START_CON"); title.magic == "CON " && !(con && con[0] == '1')) {
        std::fprintf(stderr, "[xbox360] it is signed by a console, not by Microsoft: the system starts no such title\n");
        start_title_path.clear();
    }
    if (!frames && firmware_ready) apply_console_options();
    return true;
}

// The dashboard's call of XamLoaderGetLaunchData (the first since power-on, on thread c), and each return to it: functions of
// XAM's are called first, in a frame of this call's own that also holds the two strings, each returning to this same
// instruction; then the registers are the caller's again and XAM's own code runs.
// - Where a profile is to be signed in at the start: until it is (XamUserGetSigninState), RtlSleep of 50 ms, ten seconds of
//   refreshes at most. XAM signs it in on threads of its own meanwhile; a license given to a profile counts only while that
//   profile is signed in as the package is opened (0x8167F6E0).
// - XamContentLaunchImageFromFileInternal(path, "default.xex"). Where it takes the title, the loader ends the dashboard.
bool core::start_title_call(PPC::core &c, u64 &cycles) {
    // stwu r1,-0x220(r1): the frame, its strings from +0x60 (what lies below is the calls' own), 0x110 bytes for the path
    // (XAM keeps 0x104 of one).
    static constexpr u32 PUSH_FRAME = 0x9421fde0, FRAME = 0x220, PATH = 0x60, PATH_BYTES = 0x110, IMAGE = PATH + PATH_BYTES;
    static constexpr u32 SIGN_IN_REFRESHES = 600, SLEEP_MS = 50;
    static constexpr char image[] = "default.xex";
    cycles = 0;
    auto &r = c.regs;
    const u64 here = c.cia;
    const auto call = [&](start_title_step step, u32 function, u64 a, u64 b) {
        start_title_now = step;
        r.gpr[3] = a, r.gpr[4] = b;
        r.lr = here;
        r.pc = c.next_address(here + (static_cast<i64>(function) - static_cast<i64>(XAM_GET_LAUNCH_DATA)));
        return true;
    };
    const auto start = [&] {
        std::fprintf(stderr, "[xbox360] XAM asked to start %s (frame %llu)\n", start_title_path.c_str(), static_cast<unsigned long long>(frames));
        return call(start_title_step::starting, XAM_LAUNCH_IMAGE_FROM_FILE, r.gpr[1] + PATH, r.gpr[1] + IMAGE);
    };
    if (start_title_now == start_title_step::waiting && &cpu() == &c && !start_title_path.empty() && start_title_path.size() < PATH_BYTES) {
        // The frame made by the guest's own instruction: where its page has no translation yet, the fault is the guest's to
        // serve, and this is run again after it.
        const u64 caller = r.gpr[1];
        PPC::decode(PUSH_FRAME)->exec(c, PUSH_FRAME);
        if (r.pc != c.next_address(here + 4)) return true;
        const auto put = [&](u32 at, const char *text, size_t bytes) {
            for (size_t i = 0; i < bytes; ++i) {
                const translation t = translate(c.next_address(r.gpr[1] + at + i), access::write);
                if (t.what != translation::kind::ram || t.physical >= RAM_SIZE) return false;
                ram[t.physical] = static_cast<u8>(text[i]);
                jsm::g_ram_write_log.note(ram + t.physical, 1);
            }
            return true;
        };
        if (put(PATH, start_title_path.c_str(), start_title_path.size() + 1) && put(IMAGE, image, sizeof image)) {
            start_title_sp = r.gpr[1], start_title_lr = r.lr;
            start_title_args[0] = r.gpr[3], start_title_args[1] = r.gpr[4];
            start_title_since = frames;
            if (console_options.sign_in == 1 && console_options.profile)
                return call(start_title_step::asking_sign_in, XAM_USER_GET_SIGNIN_STATE, 0, 0);
            return start();
        }
        r.gpr[1] = caller;
        start_title_now = start_title_step::done;
        std::fprintf(stderr, "[xbox360] the title was not started: no room for its name on the dashboard's stack\n");
    } else if (start_title_now != start_title_step::waiting && start_title_now != start_title_step::done && r.gpr[1] == start_title_sp) {
        if (start_title_now == start_title_step::asking_sign_in) {
            if (static_cast<u32>(r.gpr[3]) || frames - start_title_since >= SIGN_IN_REFRESHES) return start();
            return call(start_title_step::sleeping, XAM_RTL_SLEEP, SLEEP_MS, 0);
        }
        if (start_title_now == start_title_step::sleeping) return call(start_title_step::asking_sign_in, XAM_USER_GET_SIGNIN_STATE, 0, 0);
        // (Said where it comes back: the loader may end this thread before.)
        std::fprintf(stderr, "[xbox360] the title's start: XAM answered %u%s (frame %llu)\n", static_cast<u32>(r.gpr[3]),
                     static_cast<u32>(r.gpr[3]) ? ": not started" : "", static_cast<unsigned long long>(frames));
        start_title_now = start_title_step::done;
        r.gpr[1] += FRAME;
        r.gpr[3] = start_title_args[0], r.gpr[4] = start_title_args[1];
        r.lr = start_title_lr;
    }
    PPC::decode(HOST_CALL_DISPLACED)->exec(c, HOST_CALL_DISPLACED);
    return true;
}

} // namespace XBOX360
