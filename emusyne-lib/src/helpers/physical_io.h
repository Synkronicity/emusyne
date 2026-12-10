#pragma once

#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>
#ifdef FOR_DREAMCAST
#include <stdlib.h>
#endif
#include "enums.h"
#include "helpers/sram.h"
#include "helpers/int.h"
#include "helpers/buf.h"
#include "helpers/audio_ring.h"
#include "helpers/physical_io.h"
#include "helpers/physical_io_types.h"
#include "helpers/cvec.h"

struct physical_io_device;
struct device_report_link; // helpers/device_report_link.h

enum JKEYS : i32 {
    JK_NONE,
    JK_0,
    JK_1,
    JK_2,
    JK_3,
    JK_4,
    JK_5,
    JK_6,
    JK_7,
    JK_8,
    JK_9,
    JK_Q,
    JK_W,
    JK_E,
    JK_R,
    JK_T,
    JK_P,
    JK_O,
    JK_I,
    JK_U,
    JK_Y,
    JK_A,
    JK_S,
    JK_D,
    JK_F,
    JK_G,
    JK_L,
    JK_K,
    JK_J,
    JK_H,
    JK_Z,
    JK_X,
    JK_C,
    JK_V,
    JK_M,
    JK_N,
    JK_B,
    JK_ENTER,
    JK_UP,
    JK_DOWN,
    JK_LEFT,
    JK_RIGHT,
    JK_TAB,
    JK_TILDE,
    JK_BACKSPACE,
    JK_CAPS,
    JK_SPACE,
    JK_SHIFT,
    JK_RSHIFT,
    JK_OPTION, // MAC option key
    JK_CMD, // MAC cmd key
    JK_MINUS,
    JK_EQUALS,
    JK_SQUARE_BRACKET_LEFT,
    JK_SQUARE_BRACKET_RIGHT,
    JK_QUOTE,
    JK_COMMA,
    JK_SEMICOLON,
    JK_APOSTROPHE,
    JK_SLASH_FW,
    JK_SLASH_BW,
    JK_DOT,
    JK_NUM0,
    JK_NUM1,
    JK_NUM2,
    JK_NUM3,
    JK_NUM4,
    JK_NUM5,
    JK_NUM6,
    JK_NUM7,
    JK_NUM8,
    JK_NUM9,
    JK_NUM_ENTER,
    JK_NUM_DOT,
    JK_NUM_PLUS,
    JK_NUM_MINUS,
    JK_NUM_DIVIDE,
    JK_NUM_STAR,
    JK_NUM_LOCK,
    JK_NUM_CLEAR,
    JK_ESC,
    JK_CTRL,
    JK_F1,
    JK_F2,
    JK_F3,
    JK_F4,
    JK_F5,
    JK_F6,
    JK_F7,
    // A full 101-key AT keyboard has twelve function keys, and F12 in particular is the Bochs
    // BIOS boot-menu key.
    JK_F8,
    JK_F9,
    JK_F10,
    JK_F11,
    JK_F12,
    JK_GAMEPAD_UP,
    JK_GAMEPAD_DOWN,
    JK_GAMEPAD_LEFT,
    JK_GAMEPAD_RIGHT,
    JK_GAMEPAD_PLUS,
    JK_GAMEPAD_MINUS,
    JK_GAMEPAD_A,
    JK_GAMEPAD_B,
    JK_GAMEPAD_X,
    JK_GAMEPAD_Y,
    JK_GAMEPAD_ZR,
    JK_GAMEPAD_ZL,
    JK_PGUP, // grey PgUp/PgDn (E0-extended on PC; NumLock-independent)
    JK_PGDN,
    JK_GAMEPAD_R,
    JK_GAMEPAD_L,

    // Digital button common IDs, for defaults
    DBCID_begin,
    DBCID_co_up = DBCID_begin,
    DBCID_co_down,
    DBCID_co_left,
    DBCID_co_right,
    DBCID_co_fire1,
    DBCID_co_fire2,
    DBCID_co_fire3,
    DBCID_co_fire4,
    DBCID_co_fire5,
    DBCID_co_fire6,
    DBCID_co_face_north,
    DBCID_co_face_east,
    DBCID_co_face_south,
    DBCID_co_face_west,
    DBCID_co_shoulder_left,
    DBCID_co_shoulder_right,
    DBCID_co_shoulder_left2,
    DBCID_co_shoulder_right2,
    DBCID_co_start,
    DBCID_co_select,
    DBCID_ch_power,
    DBCID_ch_pause,
    DBCID_ch_reset,
    DBCID_ch_diff_left,
    DBCID_ch_diff_right,
    DBCID_ch_color,
    DBCID_ch_game_select,
    DBCID_end = DBCID_ch_game_select,
    JK_DEL,
    // the sticks pressed in: L3, R3
    DBCID_co_stick_left,
    DBCID_co_stick_right
};

enum DIGITAL_BUTTON_KIND {
    DBK_BUTTON,
    DBK_SWITCH
};

struct HID_digital_button {
    HID_digital_button() = default;
    char name[40]{};
    DIGITAL_BUTTON_KIND kind{};
    u32 state{};
    u32 physical_state{};
    u32 virtual_state{};

    u32 id{};

    JKEYS common_id{};

    void resolve_input() { state = physical_state | virtual_state; }
};

struct HID_analog_axis {
    HID_analog_axis() = default;
    char name[40]{};
    bool enabled{true};
    u32 value{};
    u32 min{}, max{};
    u32 neutral{};
    u32 physical_value{};
    u32 id{};
    u32 virtual_value{};
    u32 virtual_active{};

    void resolve_input() { value = virtual_active ? virtual_value : physical_value; }
};

struct jsm_system;

struct JSM_REMOVABLE_STORAGE {
    char name[50]{};
    persistent_store store{};
    char slot_id[8]{};
    bool per_game_capable{};
};

struct JSM_CONTROLLER {
    char name[50]{};
    std::vector<HID_analog_axis> analog_axes{};
    std::vector<HID_digital_button> digital_buttons{};
    struct { f32 low{}, high{}; u32 duration_ms{}; u64 seq{}; } rumble{};
    // What a device shows or keeps itself, by its own numbering: lamps a game lights (0 off to 15 full) and the
    // positions of latching switches, dials and levers (the Steel Battalion controller's: steel_battalion.h).
    std::vector<u8> indicators{};
    // A device that speaks its own reports to a real one on the host: the frontend feeds this link (none for most).
    std::shared_ptr<device_report_link> report_link{};
};

struct JSM_HEX_KEYPAD {
    u32 key_states[16];
};

struct JSM_KEYBOARD {
    JKEYS key_defs[100];
    u32 key_states[100];
    u32 physical_key_states[100];
    u32 virtual_key_states[100];
    u32 num_keys;

    void resolve_key(size_t index) { key_states[index] = physical_key_states[index] | virtual_key_states[index]; }

    void resolve_inputs() {
        for (size_t index = 0; index < num_keys; index++) resolve_key(index);
    }
};



struct JSM_DISPLAY_PIXELOMETRY {
    struct {
        u32 left_hblank{}, right_hblank{};
        u32 visible{};

        u32 max_visible{};
    } cols{};

    struct {
        u32 top_vblank{}, bottom_vblank{};
        u32 visible{};

        u32 max_visible{};
    } rows{};

    struct { // Visible area not seen
        u32 left{}, right{}, top{}, bottom{};
        u32 force{}; // for things like gamegear that draw a whole frame and crop it onto an LCD
    } overscan{};

    struct { // Defines how our output is from the top-left of the frame, as defined starting before left_hblank and above top_vblank
        i32 x{}, y{};
    } offset{};

    struct {
        u32 width{}, height{};
    } outbuf_info{};
};

enum display_aspect_anchor {
    DAA_STRETCH,
    DAA_X,
    DAA_Y,
};

struct JSM_DISPLAY_GEOMETRY {
    struct {
        u32 width{}, height{};
    } physical_aspect_ratio{};

    display_aspect_anchor aspect_anchor{DAA_STRETCH};

    struct {
        u32 width{}, height{};
    } native_reference{}, native_minimum{};
};


struct JSM_DISPLAY {
    jsm::display_kinds kind{};
    bool enabled{};
    bool auxiliary{};
    double fps{};
    u64 timing_revision{};
    u64 geometry_revision{};
    char label[32]{};
    //u32 fps_override_hint{}; // Is it OK to go to a close value near this

    void *output[2]{};
    size_t output_size[2]{};
    void *output_debug_metadata[2]{};
    u32 active_draw_buffer{};

    u32 cur_output_width{}, cur_output_height{};
    u32 cur_output_interlaced{};
    u32 cur_output_bpp{};
    u32 clut[256]{};
    //u32 last_displayed;
    u16 *cur_output{};

    // geometry, used mostly for event viewer really
    JSM_DISPLAY_PIXELOMETRY pixelometry{};
    JSM_DISPLAY_GEOMETRY geometry{};

    u32 scan_x{}, scan_y{}; // Current electron gun X and Y, as defined inside the geometry above.

    void set_fps(f64 value) {
        if (value > 0.0 && fps != value) { fps = value; timing_revision++; }
    }

    void set_visible_area(u32 width, u32 height) {
        if (!width || !height) return;
        if (pixelometry.cols.visible == width && pixelometry.rows.visible == height) return;
        pixelometry.cols.visible = width;
        pixelometry.rows.visible = height;
        geometry_revision++;
    }

    void set_max_visible_area(u32 width, u32 height) {
        if (!width || !height) return;
        if (pixelometry.cols.max_visible == width && pixelometry.rows.max_visible == height) return;
        pixelometry.cols.max_visible = width;
        pixelometry.rows.max_visible = height;
        geometry_revision++;
    }

    void set_physical_aspect(u32 width, u32 height) {
        if (!width || !height) return;
        if (geometry.physical_aspect_ratio.width == width && geometry.physical_aspect_ratio.height == height) return;
        geometry.physical_aspect_ratio.width = width;
        geometry.physical_aspect_ratio.height = height;
        geometry_revision++;
    }

    void set_aspect_anchor(display_aspect_anchor anchor) {
        if (geometry.aspect_anchor == anchor) return;
        geometry.aspect_anchor = anchor;
        geometry_revision++;
    }

    void set_native_reference(u32 width, u32 height) {
        if (geometry.native_reference.width == width && geometry.native_reference.height == height) return;
        geometry.native_reference.width = width;
        geometry.native_reference.height = height;
        geometry_revision++;
    }

    void set_native_minimum(u32 width, u32 height) {
        if (geometry.native_minimum.width == width && geometry.native_minimum.height == height) return;
        geometry.native_minimum.width = width;
        geometry.native_minimum.height = height;
        geometry_revision++;
    }

    void allocate_output(u32 index, size_t size) {
        if (index >= 2) return;
        if (output[index] != nullptr) free(output[index]);
        output[index] = size ? malloc(size) : nullptr;
        output_size[index] = output[index] ? size : 0;
    }

    void clear_output(u32 index) {
        if (index >= 2 || output[index] == nullptr || output_size[index] == 0) return;
        memset(output[index], 0, output_size[index]);
    }

    void clear_outputs() {
        clear_output(0);
        clear_output(1);
    }

    ~JSM_DISPLAY() {
        if (output[0] != nullptr) { free(output[0]); output[0] = nullptr; output_size[0] = 0; }
        if (output[1] != nullptr) { free(output[1]); output[1] = nullptr; output_size[1] = 0; }
        if (output_debug_metadata[0] != nullptr) { free(output_debug_metadata[0]); output_debug_metadata[0] = nullptr; }
        if (output_debug_metadata[1] != nullptr) { free(output_debug_metadata[1]); output_debug_metadata[1] = nullptr; }
    }

    cvec_ptr<physical_io_device> pio{};

};

struct JSM_MOUSE {
    u32 buttons{};
    i32 new_x{}, new_y{}, new_wheel{};
    void *poll_ctx{};
    void (*poll)(void *ctx, i32 &dx, i32 &dy, i32 &dwheel, u32 &buttons){};
    void (*poll_until)(void *ctx, u64 host_ns, i32 &dx, i32 &dy, i32 &dwheel, u32 &buttons){};
    HID_digital_button *left_button{};
    HID_digital_button *right_button{};
    struct {
        i32 x{}, y{}, down{};
        bool valid{};
    } abs{};
    cvec_ptr<physical_io_device> pio{};
};

struct JSM_CHASSIS {
    //struct cvec indicators;
    std::vector<HID_digital_button> digital_buttons{};
    cvec_ptr<physical_io_device> pio{};

    // Find a button by its common_id (DBCID).  Returns nullptr if not present.
    HID_digital_button* find_button(JKEYS id) {
        for (auto& b : digital_buttons)
            if (b.common_id == id) return &b;
        return nullptr;
    }
    const HID_digital_button* find_button(JKEYS id) const {
        for (auto& b : digital_buttons)
            if (b.common_id == id) return &b;
        return nullptr;
    }
    // Convenience: return the button's state (0 if not found).
    u32 button_state(JKEYS id) const {
        const HID_digital_button* b = find_button(id);
        return b ? b->state : 0u;
    }
};

// A voice peripheral (the Xbox Communicator): a microphone and an earpiece, both one channel at sample_rate. The
// core owns the rings: it reads `mic` and fills `headset`. While the device is connected and enabled the frontend
// opens a host microphone and output for it (the ones its settings name for `label`), fills `mic` and drains
// `headset`; the core never touches a host device.
struct JSM_VOICE {
    u32 sample_rate{};
    audio_mono_ring *mic{};
    audio_mono_ring *headset{};
    char label[32]{}; // which one, as settings name it: "Xbox Communicator 1A"
    // Counts of the game's microphone reads and earpiece writes (the core's thread writes them; the frontend
    // reads them with atomic_ref): the host's devices open only while a game uses them.
    u32 mic_reads{}, earpiece_writes{};
};

// 5.1 as AC-3 orders it.
enum jsm_audio_layout : u32 { JSM_AUDIO_STEREO = 0, JSM_AUDIO_5_1 = 1 /* L C R Ls Rs LFE */ };

struct JSM_AUDIO_CHANNEL {
    u32 sample_rate{};
    u32 left{}, right{};
    u32 num{};
    u32 max_channels{2};
    u32 layout{JSM_AUDIO_STEREO};
    u32 low_pass_filter{};
    // Per-stream mixing weight applied by the GUI before summing to output.
    // Default 1.0 — correct for cores with a single stream.
    // Multi-stream cores (e.g. Genesis YM2612 + SN76489) set different values.
    float mix_volume{1.0f};
    // Populated by the GUI after allocating the ring.
    // Cores read this pointer in audio_rings_ready() to obtain their push target.
    audio_output_ring *ring{};
    void *samples[2]{};
    u32 last_written{};
};

struct JSM_TOUCHSCREEN {
    struct {
        i32 x{}, y{}, down{};
    } touch;
    struct {
        i32 width{}, height{};
        i32 x_offset{}, y_offset{};
    } params{};
};

struct JSM_LIGHTGUN {
    struct {
        i32 x{}, y{}, trigger{}, onscreen{};
        i32 start{}, b{}, up{}, down{}, left{}, right{};
    } aim;
    struct {
        i32 width{}, height{};
        i32 x_offset{}, y_offset{};
    } params{};
};

struct JSM_CARTRIDGE_PORT {
    void (*load_cart)(jsm_system *ptr, multi_file_set& mfs, physical_io_device &whichpio){};
    void (*unload_cart)(jsm_system *ptr){};
    persistent_store SRAM{};
};

struct JSM_NVRAM {
    persistent_store store{};
    char label[24]{};
};

struct rtc_datetime {
    u16 year{};
    u8 month{1};
    u8 day{1};
    u8 hour{};
    u8 minute{};
    u8 second{};
    u8 weekday{};
};

enum rtc_time_source { RTC_SOURCE_WALLCLOCK = 0, RTC_SOURCE_USER = 1 };

struct JSM_RTC {
    bool present{false};
    bool has_date{true};
    bool wall_valid{false};
    rtc_time_source source{RTC_SOURCE_WALLCLOCK};
    bool reseed{false};
    rtc_datetime wall{};
    rtc_datetime user{};
    rtc_datetime game{};
    i64 utc_offset{};
    char label[24]{};
};

enum disc_drive_mechanism {
    DDM_floppy,
    DDM_slot_load,
    DDM_tray,
    DDM_generic_attach,
};

struct JSM_DISC_DRIVE {
    void (*insert_disc)(jsm_system *ptr, physical_io_device &pio, multi_file_set& mfs){};
    void (*remove_disc)(jsm_system *ptr){};
    void (*close_drive)(jsm_system *ptr){};
    void (*open_drive)(jsm_system *ptr){};
    disc_drive_mechanism mechanism{DDM_generic_attach};
    bool motor_on{};  // drive motor spinning — controls activity light
    bool media_present{};
    bool door_open{};
};

struct JSM_AUDIO_CASSETTE {
    void (*insert_tape)(jsm_system *ptr, physical_io_device &pio, multi_file_set& mfs, BUF* sram){};
    void (*remove_tape)(jsm_system *ptr){};
    void (*rewind)(jsm_system *ptr){};
    void (*play)(jsm_system *ptr){};
    void (*stop)(jsm_system *ptr){};
};

struct physical_io_device {
    physical_io_device() {};
    ~physical_io_device();
    // Move constructor
    physical_io_device(physical_io_device&& other) noexcept {
        move_from(std::move(other));
    }

    // Move assignment
    physical_io_device& operator=(physical_io_device&& other) noexcept {
        if (this != &other) {
            destroy_active_member();
            move_from(std::move(other));
        }
        return *this;
    }
    IO_CLASSES kind{};

    bool connected{};
    bool enabled{};
    void *sys_ptr{};
    u32 id{};
    void init(IO_CLASSES kind, bool enabled, bool connected, bool input, bool output);

    u32 input{};
    u32 output{};

    union {
        JSM_CONTROLLER controller{};
        JSM_REMOVABLE_STORAGE removable_storage;
        JSM_KEYBOARD keyboard;
        JSM_DISPLAY display;
        JSM_MOUSE mouse;
        JSM_CHASSIS chassis;
        JSM_AUDIO_CHANNEL audio_channel;
        JSM_CARTRIDGE_PORT cartridge_port;
        JSM_DISC_DRIVE disc_drive;
        JSM_AUDIO_CASSETTE audio_cassette;
        JSM_TOUCHSCREEN touchscreen;
        JSM_LIGHTGUN lightgun;
        JSM_HEX_KEYPAD hex_keypad;
        JSM_NVRAM nvram;
        JSM_RTC rtc;
        JSM_VOICE voice;
    };

private:
    void destroy_active_member() noexcept;
    void move_from(physical_io_device&& other) noexcept;
};

void pio_new_button(JSM_CONTROLLER* cnt, const char* name, enum JKEYS common_id);
bool pio_bind_buttons(JSM_CONTROLLER &controller, std::vector<HID_digital_button *> &buttons,
    std::initializer_list<std::string_view> ids);
JKEYS jkey_for_hid_semantic(std::string_view semantic_id);
JKEYS jkey_for_hid_key_token(std::string_view token);
std::string_view hid_key_token_for_jkey(JKEYS key);
