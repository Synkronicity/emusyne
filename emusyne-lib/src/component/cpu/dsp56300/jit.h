#pragma once
#include "dsp56300.h"
#include <array>
#include <deque>
#include <unordered_map>
#include <memory>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

struct MIR_context;
namespace DSP56300::JIT {
enum class exit : u32 {
    next,
    stopped,
    interpret,
};
enum class exit_why : u8 { other, chainable, leaving, dynamic, budget, interpret, stopped, step };
inline constexpr const char *exit_why_names[8]{"other", "chainable", "leaving", "dynamic", "budget", "interpret", "stopped", "step"};
struct mode {
    u32 sr_high{}; // SR bits 8-23: the mask, scaling, SC, DM, LF, FV, SA, CE, SM, RM
    u32 omr_bits{}; // OMR's SEN and XYS
    u32 la{};
    std::array<u32, 8> m{};
    bool operator==(const mode &) const = default;
};
// A DO pushed {LA, LC} and then {loop top, SR}; a call pushed {return address, SR}.
struct stack_check {
    u32 depth{};
    u32 ssh{};
    bool check_ssh{};
    u32 ssl_mask{}, ssl{};
};
struct region;
struct entry {
    region *owner{};
    u32 pc{}, index{};
    mode key{};
    std::vector<stack_check> stack;
    u32 on_chip{};
    bool rep_resume{};
    u32 rep_word{};
    u32 vector{};
};
using drive_code = u64 (*)(core *, u64 budget, const void *code, u64 entry);
struct dispatch_slot { const void *code{}; i64 entry{}; };
struct dispatch_table {
    mode key{};
    std::array<dispatch_slot, 0x2000> slots{};
};
struct location {
    enum : u8 { reg, stack32, stack64, constant } kind{};
    u8 base{};
    u64 value{};
};
struct fault_site {
    u32 pc{};
    i64 left_adjust{};
    // an accumulator (56 bits), a word (24 bits), a CCR flag, or E and U: SR bits 5 and 4
    struct item { enum : u8 { accumulator, word, flag, eu } kind{}; u8 bit{}; u32 offset{}; };
    std::vector<item> items;
};
struct fault_point {
    u32 offset{}, site{};
    std::vector<location> at;
};
struct region {
    const void *code{};
    u32 pc{};
    mode key{};
    u64 hash{};
    std::vector<u32> words;
    std::vector<std::unique_ptr<entry>> entries;
    bool valid{true};
    bool retired{};
    u32 instructions{}, blocks{};
    u64 runs{}, ran{};
    core *dsp{};
    uintptr_t machine{};
    size_t machine_bytes{};
    std::vector<fault_site> sites;
    std::vector<fault_point> points;
    uintptr_t landing{};
    struct block_profile { u64 passes{}; u32 pc{}, instructions{}, offset{~0u}; };
    std::vector<block_profile> profile;
    ~region();
};
struct request { u32 pc{}; mode key{}; u32 loop_top{}; bool rep_resume{}; u32 rep_word{}; u32 vector{}; };
struct statistics {
    u64 regions{}, compile_ns{}, failed{}, entries_run{}, misses{}, invalidations{};
    u64 window_faults{}, window_fallbacks{};
    u64 stale{};
    u64 flushes{};
    u64 revived{};
    u64 background_ns{};
    u64 exits[3]{};
    u64 chained{};
    std::array<u64, 8> exit_whys{};
    u64 chain_stub{}, chain_held{};
#if defined(XBOX_DIAG)
    std::array<u64, 15> helpers{};
    std::unordered_map<u32, u64> data_words;
    std::array<u64, 64> register_writes{};
    std::unordered_map<u64, u64> sr_writes;
    std::unordered_map<u64, u64> m_writes;
#endif
};
#if defined(XBOX_DIAG)
extern const char *const helper_names[15];
#endif
struct compile_space { MIR_context *ctx{}; u32 *names{}; };
struct compile_input { std::array<u32, 0x1000> program{}; bool window{}; };
struct spin_lock {
    std::atomic<bool> held{};
    void lock() { while (held.exchange(true, std::memory_order_acquire)) while (held.load(std::memory_order_relaxed)) {} }
    void unlock() { held.store(false, std::memory_order_release); }
};
struct background;
struct state {
    state();
    ~state();
    MIR_context *ctx{};
    u32 names{};
    drive_code drive{};
    const void *return_stub{};
    std::vector<std::unique_ptr<dispatch_table>> tables;
    dispatch_table &table_for(const mode &key);
    spin_lock tables_lock;
    std::vector<std::unique_ptr<region>> regions;
    u64 checked_revision{~0ull};
    std::array<std::vector<entry *>, 0x2000> at{};
    std::array<entry *, 0x2000> last{};
    std::vector<request> queue;
    std::vector<std::vector<request>> failed = std::vector<std::vector<request>>(0x2000);
    bool enabled{}, check{}, census{};
    bool async{};
    std::unique_ptr<background> worker;
    std::vector<request> pending;
    statistics stats;
    std::unique_ptr<core> shadow;
    bool program_changed{};
    std::array<std::atomic<bool>, 0x2000> checked_sites{};
    bool abort_on_mismatch{true};
    u64 mismatches{};
};
void configure(core &dsp, const char *name);
void enable(core &dsp, bool check, bool abort_on_mismatch);
void reset(core &dsp);
void report_regions(const core &dsp, const char *name, u32 top);
void report_profile(const core &dsp, const char *name, u32 top);
struct window_backend {
    bool (*resident)(){};
    void *(*reserve)(size_t bytes, void *at){};
    bool (*map)(u64 va, const void *backing, size_t bytes){};
    bool (*unmap)(u64 va, size_t bytes){};
};
void install_window_backend(const window_backend &backend);
bool window_ready(core &dsp);
void add_window_code(region &r);
void remove_window_code(region &r);
bool handle_window_fault(u64 address, const u64 *gpr, u64 &pc);
std::unique_ptr<region> compile(core &dsp, state &jit, const request &wanted, compile_space space, bool window, bool &fell_back);
bool flush_if_full(core &dsp, state &jit);
void prepare_context(core &dsp, state &jit);
struct finished { request wanted; std::unique_ptr<region> compiled; bool fell_back{}; u64 ns{}; u64 revision{}; };
void start_background(core &dsp, state &jit);
void submit(core &dsp, state &jit, const request &wanted);
std::vector<finished> take_finished(state &jit);
u64 hash_words(const core &dsp, const std::vector<u32> &words);
extern "C" {
u64 dsp56300_jit_read_peripheral(core *dsp, u64 address, u64 instructions);
u64 dsp56300_jit_write_peripheral(core *dsp, u64 address, u64 value, u64 instructions, u64 word);
u64 dsp56300_jit_end_loop(core *dsp, u64 word);
u64 dsp56300_jit_spin(core *dsp, u64 instructions, i64 left, u64 period);
u64 dsp56300_jit_push(core *dsp, u64 ssh, u64 ssl, u64 word);
u64 dsp56300_jit_read_register(core *dsp, u64 code, u64 word);
u64 dsp56300_jit_write_register(core *dsp, u64 code, u64 value, u64 word);
u64 dsp56300_jit_loop_step(core *dsp, u64 fall_through, u64 word);
u64 dsp56300_jit_return_step(core *dsp, u64 next, u64 word);
u64 dsp56300_jit_pull(core *dsp, u64 word);
// RTI: PC and SR come back from the stack
u64 dsp56300_jit_rti(core *dsp, u64 word);
// P memory for MOVE(M)
u64 dsp56300_jit_read_program(core *dsp, u64 address, u64 word);
u64 dsp56300_jit_read_data(core *dsp, u64 y, u64 address, u64 instructions, u64 word);
u64 dsp56300_jit_write_data(core *dsp, u64 y, u64 address, u64 value, u64 instructions, u64 word);
u64 dsp56300_jit_write_program(core *dsp, u64 address, u64 value, u64 word);
// RESET: the DMA controller returns to its reset state
u64 dsp56300_jit_reset_peripherals(core *dsp, u64 instructions);
void dsp56300_jit_driver_frame();
}

enum : u64 { helper_ok = 0, helper_exit_after = 1, helper_stopped = 2, helper_failed = ~0ull };
}
