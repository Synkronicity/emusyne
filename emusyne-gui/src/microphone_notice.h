#pragma once
// The microphone an Xbox title is played with (XBOX::title_quirks::microphone): plugged in at its start where no
// microphone is (reconcile_follow_plugs), and a notice when Settings' microphone is off or none is plugged in
// (imgui_emusyne_app::render_microphone_notice).
#include <string>
#include <string_view>

#include "helpers/int.h"

struct emulation_session;
struct full_system;
using device_instance_id = u64;

// The running Xbox disc's title id, else 0.
u32 running_xbox_title(const full_system &fsys);
// The device type the running title's play needs (xbox.karaoke_microphone, xbox.communicator), else null.
const char *title_microphone_type(const full_system &fsys);
// A Karaoke Microphone or a Communicator.
bool microphone_device_type(std::string_view device_type_id);

// The controllers' expansion slots: a microphone in any, and the free slot `wanted` goes in: the first controller's
// with a free slot A in port order, else the first with a free slot B (never B for the Communicator, the voice
// driver's only slot being A).
struct microphone_slots {
    bool microphone{};
    device_instance_id free_parent{};
    std::string free_port, free_path; // the slot's id and its peripheral profile path (controller.1/slot.1)
    int free_controller{};            // its controller's port number
};
microphone_slots scan_microphone_slots(const emulation_session &session, device_instance_id root_id,
                                       std::string_view wanted);
