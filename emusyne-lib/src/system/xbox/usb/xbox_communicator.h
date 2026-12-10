#pragma once
#include "component/usb/device.h"
#include "helpers/audio_ring.h"
#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"
#include "xbox_memory_unit.h"
#include <vector>

namespace XBOX::USB {
// The Xbox Communicator, 045E:0283: a headset's earpiece and microphone in a controller's top expansion slot
// (the voice driver takes no other). Two interfaces of class 78h, each its own XAPI device: interface 0 the
// headphone, isochronous OUT endpoint 4, interface 1 the microphone, isochronous IN endpoint 5, 48-byte packets
// every frame. Both carry 16-bit mono PCM at one rate, 16 kHz from power-up; a title sets 8, 11.025, 16, 22.05
// or 24 kHz with a vendor SET_FEATURE when it opens voice, and turns the microphone's AGC on after it.
// The host's audio reaches the microphone through `mic` and leaves the earpiece through `headset` (the
// frontend's side of `voice`). With fixed timing a frame's samples are taken at the frame's start, as the
// frame's pad state is; with host timing each packet takes what the host has delivered. Either way they wait in a
// small jitter buffer: the host delivers in chunks on its own clock, the game takes 1 ms packets on the machine's.
// The karaoke microphone module (045E:0501, the Music Mixer's and the karaoke games' "high fidelity" microphone) is
// the same function with no earpiece: one interface of class 79h, subclass 1, its isochronous IN endpoint 1 sized
// for 48 kHz (96 bytes a frame), the rate it runs at until a title asks for another.
struct communicator final : ::USB::device {
    enum class variant : u8 { communicator, karaoke };
    static constexpr u32 ring_samples = 1u << 15; // 1.4 s at 24 kHz
    physical_io_device voice{};
    audio_mono_ring mic, headset;

    explicit communicator(u32 instance, variant kind = variant::communicator);
    const variant kind;
    void bus_reset() override;
    void start_of_frame() override;
    // The emulated frame starts (fixed timing: `frame_by_frame`): the microphone's samples for it are taken
    // from the host, the earpiece's from the frame before go to the host.
    void frame_boundary(bool frame_by_frame);
    [[nodiscard]] u32 rate() const;
protected:
    u8 control_packet_size() const override { return 8; }
    std::span<const u8> descriptor(u8 type, u8 index) const override;
    bool request(const ::USB::setup_packet &setup, std::span<const u8> data, std::vector<u8> &reply) override;
    ::USB::handshake data_in(u8 endpoint, std::span<u8> data, u32 &count) override;
    ::USB::handshake data_out(u8 endpoint, std::span<const u8> data) override;
    bool configure(u8 value) override;
private:
    void set_rate(u8 index);
    void set_rate_hz(u32 hz);
    [[nodiscard]] u32 packet_samples() const;
    void take_from_host();
    void drop_silence(size_t excess);
    void skip_voiced(size_t excess);
    void restart_flow();
    void fill_packet(f32 *out, u32 samples);
    u32 rate_hz{16000};
    bool agc{};
    bool frame_by_frame{};
    u32 frame_count{};
    u32 configurations{}; // SET_CONFIGURATIONs that set it up, over its life
    // Microphone samples taken from the host and not yet sent, and the earpiece's received this frame.
    std::vector<f32> backlog, earpiece;
    // The jitter buffer. Silence goes out until `cushion` samples wait past a packet's own; then the samples
    // flow, faded in. The fewest left waiting after a packet over a window of packets (the floor: `floor_seen`
    // over a long window, `floor_short` a short one) is steered to the cushion: a sample dropped or repeated where
    // the sound changes least, silence dropped, or past 10 ms too many a stretch skipped with a crossfade.
    // Running dry fades out and waits for the cushion again, a larger one (to 16 ms); the cushion shrinks back
    // while the host keeps up.
    bool flowing{};
    u32 cushion{}, floor_seen{}, floor_short{}, window_packets{}, calm_windows{}, fade_in_left{}, since_growth{};
    i32 trim{}; // samples still to drop (more than 0) or repeat (less than 0), one every other packet at most
};
inline constexpr endpoint_operations communicator_operations{};
namespace DEVICE {
void *create_communicator(void *context, device_instance_id instance_id);
void *create_karaoke_microphone(void *context, device_instance_id instance_id);
void release_communicator(void *context, void *device);
void power_on_communicator(void *device);
void power_off_communicator(void *device);
attachment_endpoint_binding bind_communicator_endpoint(void *device);
void *bind_communicator_voice(void *device);
}
}
