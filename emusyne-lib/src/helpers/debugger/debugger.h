//
// Created by . on 8/2/24.
//

#pragma once
#include <map>
#include <array>
#include <algorithm>
#include <cstring>

#include "helpers/physical_io.h"
#include "helpers/int.h"
#include "helpers/cvec.h"
#include "helpers/buf.h"
#include "helpers/jsm_string.h"
#include "helpers/debugger/breakpoints.h"

#define MAX_DBGLOG_IDS 200
#define MAX_DBGLOG_LINES 100000

#define TRACEC_WHITE 0
#define TRACEC_DEFAULT TRACEC_WHITE


enum debugger_view_kinds {
    dview_null,
    dview_events,
    dview_memory,
    dview_disassembly,
    dview_image,
    dview_waveforms,
    dview_waveform2,
    dview_trace,
    dview_console,
    dview_dbglog,
    dview_source_listing,
    dview_command_list
};


#define NESMEM_CPUBUS 0
#define NESMEM_PPUBUS 1

/*
 * a dissassembly view...should default to the last-executedi nstruction.
 *
 * it should show
 *
 *
 *   addr   |  disassembly
 *
 *
 *   addr-len should be a param
 *
 *   disassemblies should come in ranges, where some ranges can't be disassembled, i.e. back-areas
 *   disassemblies should be managed in that way, if possible, to allow back-traces, but anyway.
 *
 */

namespace source_listing {
    struct realtime_vars {
        u64 current_clock_cycle{};
        u32 line_of_executing_instruction{};
        bool instruction_in_list{};
    };

    enum line_kinds {
        LK_OTHER = 0,
        LK_LABEL = 1,
        LK_CODE = 2
    };
    struct SYMBOL;
    struct LINE {
        jsm_string text{128};
        u32 line_num_in_origin{};
        u32 addr{};
        cvec_ptr<SYMBOL> symbol{};
        line_kinds kind{};
        u8 expected_data[16]{};
    };

    struct SYMBOL {
        cvec_ptr<LINE> line{};
        jsm_string name{50};
        jsm_string frt{128};
        u32 addr{};
    };

    struct view {
        view() = default;
        LINE &add_line(u32 memaddr, line_kinds kind, char *txt);
        SYMBOL &add_symbol(u32 memaddr, u32 line, char *txt);

        struct {
            void *ptr{};
            void (*func)(void *, view &, realtime_vars &){};
        } get_realtime_vars{};

        void finalize_adds();

        u32 base_addr{};
        u32 range_start{0xFFFFFFFF}, range_end{0};
        std::vector<LINE> lines{};
        std::vector<SYMBOL> symbols{};
        std::map<u32, u32> addr_to_line{};
        std::map<u32, u32> addr_to_symbol{};
        std::map<u32, u32> line_to_symbol{};


    };
}

struct disassembly_entry {
    u32 addr{};
    jsm_string dasm{100};
    jsm_string context{100};
    u32 ins_size_bytes{};

    void clear_for_reuse();
};

struct disassembly_entry_strings {
    char addr[100]{};
    char dasm[200]{};
    char context[400]{};
};

enum cpu_reg_kinds {
    RK_bitflags,
    RK_bool,
    RK_int4,
    RK_int8,
    RK_int16,
    RK_int32,
    RK_float,
    RK_double
};

struct disassembly_vars {
    u64 current_clock_cycle{};
    u32 address_of_executing_instruction{};
};

struct debugger_interface;
struct cpu_reg_context {
    void render(char* outbuf, size_t outbuf_sz);

    cpu_reg_kinds kind{};
    union {
        u8 bool_data;
        u8 int4_data;
        u8 int8_data;
        u16 int16_data;
        u32 int32_data;
        float float_data;
        double double_data{};
    };

    char name[20]{};
    u32 is_bitflag{};
    u32 index{};
    int (*custom_render)(cpu_reg_context*, void *outbuf, size_t outbuf_sz){};
};

struct memory_view_module {
    u32 addr_start{}, addr_end{};
    u32 addr_digits{};
    u32 id{};
    struct {
        char names[50][50]{};
        u32 current{};
        u32 num{};
    } text_views{};
    void *read_mem16_ptr{};
    void (*read_mem16)(void *ptr, u32 addr, void *dest){};
    void *render_ascii_ptr{};
    u8 (*render_ascii)(void *ptr, u32 interp_kind, u8 ch){};
    char name[50]{};
    char *input_buf{};
};

struct memory_view {
    memory_view() {
        modules.reserve(50);
    }
    ~memory_view() {}
    memory_view_module *get_module(u32 id);
    u32 num_modules();
    void add_module(const char *name, u32 inid, u32 addr_digits, u32 range_start, u32 range_end, void *readptr, void (*readmem16func)(void *ptr, u32 addr, void *dest));

    std::vector<memory_view_module> modules{}; //50

    // 16 bytes per row!

    // Input
    u32 display_start_addr{};
    u32 current_id{};

    u32 force_refresh{};
    u32 old_top_display{};
};

struct disassembly_view {
    disassembly_view();
    int get_rows(u32 instruction_addr, u32 bytes_before, u32 total_lines, std::vector<disassembly_entry_strings> &out_lines);
    void dirty_mem(u32 mem_bus, u32 addr_start, u32 addr_end);

    u32 mem_start{};
    u32 mem_end{};
    std::vector<u32> dirty_range_indices{}; // 100 indices of dirty ranges we can re-use
    struct {
        std::vector<cpu_reg_context> regs{}; // 32 cpu_reg_context
    } cpu{};
    breakpoints_t breakpoints{};
    jsm_string processor_name{40};
    const char *gdb_arch{"sh4"};
    const char *gdb_feature{"org.gnu.gdb.sh.core"};

    u32 addr_column_size{}; // how many columns to put in address of disassembly view
    u32 has_context{};

    struct { // get_disassembly_vars gets variables for disassembly such as address of currently-executing instructions
        void *ptr{};
        disassembly_vars (*func)(void *, disassembly_view &){};
    } get_disassembly_vars{};

    struct { // fill_view fills out variables and stuff
        void *ptr{};
        void (*func)(void *, disassembly_view &){};
    } fill_view{};

    struct {
        void *ptr{};
        int (*func)(void *, u32 addr, char *out, size_t out_sz){};
    } print_addr{};

    struct {
        void *ptr{};
        void (*func)(void *, u32 addr, u32 lines_before, u32 total_lines, std::vector<disassembly_entry_strings> &out_lines){};
    } adv_get_rows{};

    struct { // get_disaassembly gets disasssembly
        void *ptr{};
        void (*func)(void *, disassembly_view &dview, disassembly_entry &entry){};
    } get_disassembly{};
};

struct event_category {
    char name[50]{};
    u32 color{};
    u32 id{};
};

enum debugger_event_kind {
    dek_pix_square,
    dek_line
};

struct debugger_event_update {
    u64 frame_num, mclks;
    u32 scan_x, scan_y;
};

struct debugger_event {
    debugger_event() {
        updates[0].reserve(100);
        updates[1].reserve(100);
    }
    cvec_ptr<event_category> category{};
    char name[50]{};

    std::vector<debugger_event_update>updates[2]{};
    u32 updates_index=1;
    u32 color{};
    u32 category_id{};
    u32 display_enabled{};

    struct {
        char context[50]{};
    } tag{};

    struct {
        u32 order{};
    } list{};

    struct {
        u32 enabled{};
        debugger_event_kind kind{};
    } display{};
};

enum ev_timing_kind {
    ev_timing_scanxy,
    ev_timing_master_clock
};


struct console_view {
    void add_char(u8 c);
    void add_cstr(char *s);
    void render_to_buffer(char *output, u64 sz);

    jsm_string buffer[2] = {jsm_string(1024*1024), jsm_string(1024*1024)};
    char name[100]{};
    u32 updated{};
    u32 cur_buf{};
};

enum dbglog_severity {
    DBGLS_FATAL,
    DBGLS_ERROR,
    DBGLS_WARN,
    DBGLS_INFO,
    DBGLS_DEBUG,
    DBGLS_TRACE
};

struct dbglog_entry {
    u32 category_id{};
    u64 timecode{};
    dbglog_severity severity{};
    jsm_string text{200}, extra{250};
    bool file_written{};
};

struct dbglog_view;
struct dbglog_category_node {
    char name[100]{};
    char short_name[20]{};
    u32 category_id{};
    u32 color{};
    bool enabled{};
    bool break_on_fire{};

    std::vector<dbglog_category_node> children{};
    dbglog_category_node *parent{};
    dbglog_category_node &add_node(dbglog_view &dv, const char *name, const char *short_name, u32 id, u32 color);
};

struct dbglog_view {
    void add_item(u32 id, u64 timecode, dbglog_severity severity, const char *txt);
    void extra_printf( const char *format, ...);
    void add_printf(u32 id, u64 timecode, dbglog_severity severity, const char *format, ...);
    void render_to_buffer(char *output, u64 sz);
    u32 count_visible_lines();
    u32 get_nth_visible(u32 n);
    u32 get_next_visible(u32 start);
    dbglog_category_node &get_category_root();

    char name[100]{};

    u32 ids_enabled[MAX_DBGLOG_IDS]{};
    dbglog_category_node *id_to_category[MAX_DBGLOG_IDS]{};
    u64 id_to_last_fires[MAX_DBGLOG_IDS]{};
    u32 id_to_color[MAX_DBGLOG_IDS]{};
    u32 id_break[MAX_DBGLOG_IDS]{};
    u32 updated{};
    bool has_extra{};

    struct {
        dbglog_entry data[MAX_DBGLOG_LINES]{};
        u32 first_entry{}, next_entry{}, len{};
    } items{};

    dbglog_entry *last_added{};

    dbglog_category_node category_root{};
};

struct events_view {
    events_view() {
        events.reserve(1000);
        categories.reserve(100);
    }
    void add_event(u32 category_id, const char *name, u32 color, debugger_event_kind display_kind, u32 default_enable, u32 order, const char* context, u32 id);
    void report_event(i32 event_id);
    void render(u32 *buf, u32 out_width, u32 out_height);
    void report_draw_start();
    void report_frame();
    void report_line(i32 line_num);
    void add_category(const char *name, u32 color, u32 id);
    std::vector<debugger_event> events{}; // prealloc 1000?

    ev_timing_kind timing{};

    std::vector<event_category> categories{};
    u64 current_frame=-1;

    u32 index_in_use{};

    u64 last_frame=-1;
    u32 keep_last_frame{};
    cvec_ptr<physical_io_device> associated_display{};

    struct events_view_master_clocks {
        u64 per_line{};
        u64 lines[2][1024]{};
        u64 draw_starts[2][1024]{};
        u32 height{};
        i32 cur_line{};
        u64 *ptr{};
        u32 back_buffer=1;
        u32 front_buffer{};
    } master_clocks{};


    struct DVDP {
        u32 width{}, height{};
        float width_scale{}, height_scale{};
        u32 *buf{};
        u64 frame_num=-2;
    } display[2]{};
};

struct ivec2 {
    i32 x, y;
};

struct debugger_view;
struct debugger_update_func {
    void *ptr;
    void (*func)(debugger_interface*, debugger_view *, void *, u32);
};

enum debug_waveform_kinds {
    dwk_none,
    dwk_main,
    dwk_channel
};

struct debug_waveform {
    char name[50]{};
    bool ch_output_enabled{true};
    u32 default_clock_divider{};
    u32 clock_divider{};
    u32 samples_requested{};
    u32 samples_rendered{};
    bool is_unsigned{};
    BUF buf{8192}; // height*width. value -1...1
    debug_waveform_kinds kind{};
    bool stereo{false};

    struct {
        double next_sample_cycle{};
        double cycle_stride{};
        u32 buf_pos{};
    } user{};

    inline void setup(float cycles_per_frame) {
        if (samples_requested == 0) return;
        samples_rendered    = samples_requested;
        user.cycle_stride   = cycles_per_frame / static_cast<float>(samples_requested);
        user.buf_pos        = 0;
    }
};

template<typename T>
static inline void dbg_wf_setup(debug_waveform &wf, f32 cycles_per_frame, T &ext_enable)
{
    wf.setup(cycles_per_frame);
    ext_enable = wf.ch_output_enabled;
}

static inline bool dbg_wf_cadence(const debug_waveform &wf, f32 cycles_per_frame, u64 now,
                                  f64 &cycles_per_sample, f64 &next_cycle)
{
    if (wf.samples_requested == 0) return false;
    cycles_per_sample = static_cast<f64>(cycles_per_frame) / static_cast<f64>(wf.samples_requested);
    next_cycle = static_cast<f64>(now) + cycles_per_sample;
    return true;
}

template<typename T>
static inline bool dbg_wf_schedule(debug_waveform &wf, f32 cycles_per_frame, u64 now, T &ext_enable,
                                   f64 &cycles_per_sample, f64 &next_cycle)
{
    dbg_wf_setup(wf, cycles_per_frame, ext_enable);
    return dbg_wf_cadence(wf, cycles_per_frame, now, cycles_per_sample, next_cycle);
}

namespace debug::waveform2 {
    enum kinds {
        wk_big=0, // 400 samples
        wk_medium=1, // 200 samples
        wk_small=2 // 50? samples
    };

    struct wf {
        char name[100]{};
        bool ch_output_solo{false};
        u32 samples_requested{};
        u32 samples_rendered{};
        bool is_unsigned{false};
        bool start_at_0{false};
        bool stereo{false};
        kinds kind{};
        bool force_own_line{false};
        bool extra_data{false};
        char extra_data_str[100];
        BUF buf[3]{::BUF(8192), ::BUF(8192), ::BUF(8192)}; // Max 400 samples, floating-point, stereo = 3200 samples.
        u32 rendering_buf{0}; // buf to render to. keeps a history up to 3!

        struct {
            double next_sample_cycle{};
            double cycle_stride{};
            u32 buf_pos{};
        } user{};

        inline void setup(double cycles_per_frame) {
            if (samples_requested == 0) return;
            samples_rendered  = samples_requested;
            user.cycle_stride = cycles_per_frame / static_cast<double>(samples_requested);
            user.buf_pos      = 0;
            rendering_buf     = (rendering_buf + 1) % 3;

            size_t sample_count = static_cast<size_t>(samples_requested) * (stereo ? 2 : 1);
            size_t byte_count = std::min(buf[rendering_buf].size, sample_count * sizeof(float));
            if (byte_count) memset(buf[rendering_buf].ptr, 0, byte_count);
        }
    };

    struct view_node {
        char name[100];
        view_node *add_child_wf(kinds kind_in, cvec_ptr<view_node> &wfptr);
        view_node &add_child_category(const char *name_in, u32 num_reserve);
        wf data{}; // for child-less nodes and the main output
        std::vector<view_node> children{}; // For branches/root!
        view_node *parent{};
        void *user_ptr{};
    };

    struct view {
        char name[100]{};
        view_node root{};
        bool any_solo{};
    };


    // True when wf is non-null and has samples to collect this frame.
    static inline bool wf_requested(const wf *w)
    {
        return w && w->samples_requested > 0;
    }

    static inline bool wf_setup(wf *w, double cycles_per_frame)
    {
        if (!w) return false;
        w->setup(cycles_per_frame);
        return w->samples_requested > 0;
    }

    static inline bool wf_cadence(const wf *w, f64 cycles_per_frame, u64 now,
                                  f64 &cycles_per_sample, f64 &next_cycle)
    {
        if (!wf_requested(w)) return false;
        cycles_per_sample = cycles_per_frame / static_cast<f64>(w->samples_requested);
        next_cycle = static_cast<f64>(now) + cycles_per_sample;
        return true;
    }

    // Push one mono sample.  Returns false when the buffer is full so the
    // caller can stop scheduling further events.
    static inline bool wf_push_mono(wf *w, float sample)
    {
        if (!w || w->user.buf_pos >= w->samples_requested) return false;
        static_cast<float *>(w->buf[w->rendering_buf].ptr)[w->user.buf_pos++] = sample;
        return w->user.buf_pos < w->samples_requested;
    }

    // Push one interleaved stereo sample pair.  Returns false when full.
    static inline bool wf_push_stereo(wf *w, float left, float right)
    {
        if (!w || (w->user.buf_pos + 1) >= (w->samples_requested << 1)) return false;
        float *fb = static_cast<float *>(w->buf[w->rendering_buf].ptr);
        fb[w->user.buf_pos++] = left;
        fb[w->user.buf_pos++] = right;
        return w->user.buf_pos < (w->samples_requested << 1);
    }

    // Returns true when the channel should contribute to output.
    // nosolo is true when no channel is currently soloed (pass audio.nosolo).
    // When at least one channel is soloed, only waveforms with ch_output_solo
    // set play through.
    static inline bool wf_channel_enabled(bool nosolo, const wf *w)
    {
        return nosolo || (w && w->ch_output_solo);
    }

}

#define MAX_TRACE_COLS 20

struct trace_line {
    std::array<jsm_string, MAX_TRACE_COLS> cols = make_jsm_string_array<MAX_TRACE_COLS>(80);

    i32 source_id=-1;
    u32 empty=1;

    void clear(u32 num_cols);
};

struct trace_view_col {
    char name[50]{};
    i32 default_size=-1;
};

struct trace_view {
    trace_view();
    void add_col(const char *name, i32 default_size);
    void clear();
    void printf(u32 col, const char *format, ...);
    void startline(i32 source);
    void endline();
    trace_line *get_line(int row);

    std::vector<trace_line> lines{};
    std::vector<trace_view_col> columns{};
    trace_line *lptr{};
    u32 current_output_line{};
    i32 max_trace_lines=100;
    i32 num_trace_lines{};
    u32 waiting_for_startline{};
    u32 waiting_for_endline=1;
    u32 first_line=1;

    // User-set options...
    char name[150]{};
    u32 autoscroll{};
    u32 display_end_top{};
};

struct waveform_view {
    char name[50]{};
    std::vector<debug_waveform> waveforms{};
};


struct image_view {
    char label[50]{};
    u32 ready_for_display{};
    u32 width{}, height{};
    u32 draw_which_buf{};
    i32 mouse_x{}, mouse_y{};
    bool is_visible{};
    bool mouse_over{};
    bool mouse_clicked{};
    bool mouse_down{};
    f32 mouse_wheel{};

    struct {
        bool enable{false};
        float pos[3]{}; // x,y,z. no real bound
        float rot[2]{}; // 0=x, 1=y, range 0...1
    } FPS_controls;


    struct {
        bool exists{};
        bool enabled{};
        ivec2 p[2]{};
    } viewport{};

    debugger_update_func update_func{};

    BUF img_buf[2]{};
};

struct command_list_entry {
    u32 index{};
    u32 category{};
    char text[160]{};
};

struct command_list_view {
    char label[64]{};
    std::vector<command_list_entry> entries{};
    std::vector<u8> disabled{};
    i32 sel_index{-1};
    u64 generation{};
    const char *const *category_names{};
    u32 num_categories{};
    bool is_visible{};
    debugger_update_func update_func{};
};


enum JSMD_widgets {
    JSMD_none,
    JSMD_checkbox,
    JSMD_radiogroup,
    JSMD_textbox,
    JSMD_colorkey,
    JSMD_button,
    JSMD_combobox
};

struct debugger_widget_button
{
    char text[100]{};
    u32 value{};
};


struct debugger_widget_checkbox
{
    char text[100]{};
    u32 value{};
};

struct debugger_widget;
struct debugger_widget_radiogroup {
    void add_button(const char *text, u32 value, u32 same_line);
    char title[100]{};
    u32 value{};
    std::vector<debugger_widget> buttons{}; // debugger_widget_checkbox
};

struct debugger_widget_colorkey_item {
    char name[50]{};
    u32 color{};
    u32 hovered{};
};

struct debugger_widget_colorkey {
    void set_title(const char *str);
    void add_item(const char *str, u32 color);
    char title[100]{};
    u32 num_items{};
    debugger_widget_colorkey_item items[50]{};
};

struct debugger_widget_textbox {
    int sprintf(const char *format, ...);
    void clear();
    jsm_string contents{16000};
    bool editable{};
    i32 input_max_len{};
};

struct debugger_widget_combobox {
    void add_item(const char *text, u32 value);
    char title[64]{};
    u32 value{};
    u32 num_items{};
    char item_text[24][16]{};
    u32 item_value[24]{};
};

struct debugger_widget {
    void make(JSMD_widgets kind);
    ~debugger_widget();
    debugger_widget() = default;
    explicit debugger_widget(JSMD_widgets k) { make(k); }

    // Disable copy
    debugger_widget(const debugger_widget&) = delete;
    debugger_widget& operator=(const debugger_widget&) = delete;

    // Enable move
    debugger_widget(debugger_widget&& other) noexcept {
        move_from(std::move(other));
    }

    debugger_widget& operator=(debugger_widget&& other) noexcept {
        if (this != &other) {
            destroy_active();
            move_from(std::move(other));
        }
        return *this;
    }

    JSMD_widgets kind = JSMD_textbox;
    bool same_line{}, enabled{}, visible{};
    bool post{false};

    union {
        debugger_widget_button button;
        debugger_widget_checkbox checkbox{};
        debugger_widget_radiogroup radiogroup;
        debugger_widget_textbox textbox;
        debugger_widget_colorkey colorkey;
        debugger_widget_combobox combobox;
    };

private:
    void destroy_active();
    void move_from(debugger_widget&& other) noexcept;
};


enum debug_view_cost { DVCOST_LIGHT = 0, DVCOST_HEAVY = 1, DVCOST_HEAVY_PER_VIEW = 2 };

struct debugger_view {
    explicit debugger_view(debugger_view_kinds kind);
    ~debugger_view();

    debugger_view(const debugger_view &) = delete;
    debugger_view &operator=(const debugger_view &) = delete;

    debugger_view(debugger_view&& other) noexcept
        : kind(other.kind),
          cost(other.cost),
          update(other.update),
          options(std::move(other.options))
    {
        move_union_from(std::move(other));
        other.kind = debugger_view_kinds::dview_null; // Reset state
    }

    debugger_view_kinds kind;
    u8 cost{DVCOST_LIGHT};

    struct {
        u32 on_break{}, on_pause{}, on_step{};
        struct { u32 enabled{}; i32 line_num{}; } on_line{};
    } update{};

    std::vector<debugger_widget> options{}; //5

    union {
        disassembly_view disassembly;
        events_view events;
        image_view image;
        waveform_view waveform;
        debug::waveform2::view waveform2;
        trace_view trace{};
        console_view console;
        dbglog_view dbglog;
        memory_view memory;
        source_listing::view source_listing;
        command_list_view command_list;
    };

private:
    void move_union_from(debugger_view&& other);
    void destroy_active();
};

/* This need to be used on two sides. The application side, and the core side. */
struct debugger_interface {
    std::vector<debugger_view> views; // debugger_view
    cvec_ptr<debugger_view> make_view(debugger_view_kinds kind);
    u32 smallest_step; // smallest possible step
    bool supported_by_core;
};

//dbglog_category_node &dbglog_category_get_root(dbglog_view &dv);

void debugger_report_event(cvec_ptr<debugger_view> &viewptr, i32 event_id);
void debugger_report_frame(debugger_interface *dbgr);
void debugger_report_line(debugger_interface *dbgr, i32 line_num);
void debugger_interface_dirty_mem(debugger_interface *dbgr, u32 mem_bus, u32 addr_start, u32 addr_end);
debugger_widget &debugger_widgets_add_radiogroup(std::vector<debugger_widget> &widgets, const char *text, u32 enabled, u32 default_value, u32 same_line);
void debugger_widgets_add_textbox(std::vector<debugger_widget> &widgets, const char *text, u32 same_line);
debugger_widget &debugger_widgets_add_combobox(std::vector<debugger_widget> &widgets, const char *title, u32 default_value, u32 same_line);
void debugger_widgets_add_button(std::vector<debugger_widget> &widgets, const char *text, u32 enabled, u32 same_line);
void debugger_widgets_add_checkbox(std::vector<debugger_widget> &widgets, const char *text, bool enabled, bool default_value, bool same_line);
void memory_view_get_line(memory_view_module *mm, u32 addr, char *out);
debugger_widget &debugger_widgets_add_color_key(std::vector<debugger_widget> &widgets, const char *default_text, u32 default_visible);

#define DEBUG_REGISTER_EVENT_CATEGORY(name, id) ev.add_category(name, 0, id)
#define DEBUG_REGISTER_EVENT(name, color, category, id, default_enable) ev.add_event(category, name, color, dek_pix_square, default_enable, 0, NULL, id)
#define SET_EVENT_VIEW(x) x .dbg.events.view = th.dbg.events.view
#define SET_CPU_CPU_EVENT_ID(id, k) th.cpu.cpu.dbg.events. k = id
#define SET_CPU_EVENT_ID(id, k) th.cpu.dbg.events. k = id

#define DBG_EVENT(x) debugger_report_event(dbg.events.view, x)
#define DBG_EVENT_TH(x) debugger_report_event(th->dbg.events.view, x)
