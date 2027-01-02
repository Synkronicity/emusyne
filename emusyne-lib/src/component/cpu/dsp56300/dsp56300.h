#pragma once
#include "helpers/int.h"
#include <array>
#include <atomic>
#include <bitset>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>
#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

// The GP and EP audio DSPs: DSP56300-family cores.
namespace DSP56300 {
namespace JIT { struct state; }
inline u64 census_ticks() {
#if defined(__x86_64__) || defined(_M_X64)
    return __rdtsc();
#elif defined(__aarch64__)
    u64 v;
    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return 0;
#endif
}

enum class kind { general, encoder };
// Sixteen-bit compatibility mode (SR.SC): a 16-bit data address in $FF80-$FFFF reaches the on-chip peripherals at
// $FFFF80-$FFFFFF (the address is one-extended); every other 16-bit data address stays as it is.
constexpr u32 sc_data_address(u32 a) { return (a & 0xffff) >= 0xff80 ? a | 0xff0000 : a; }
// The data-ALU operations of a parallel instruction's low byte, manual 12.5.2: the 0JJJdkkk
// operations. The multiply family is 1QQQdkkk.
enum class alu_op : u8 {
    add, sub, tfr, cmp, neg, abs, not_, clr, tst, addr, addl, asr, asl, or_, subl, subr, and_, lsr, lsl, eor, ror, rol, rnd,
    max, maxm, adc, sbc, cmpm,
};
// source: the JJJ selector, 0 the other accumulator, 2 X, 3 Y, 4 X0, 5 Y0, 6 X1, 7 Y1; for a
// multiply the QQQ pair. flags, multiply: bit0 round, bit1 accumulate, bit2 negate.
struct alu_operation {
    enum class form : u8 { none, alu, multiply };
    form kind{};
    alu_op op{};
    u8 accumulator{}, source{}, flags{};
};
// Modes 0-7 are the MMM address register modes on Rn: (Rn)-Nn, (Rn)+Nn, (Rn)-, (Rn)+, (Rn),
// (Rn+Nn), (unused), -(Rn).
struct operand {
    enum : u8 { absolute = 8, immediate = 9, reg = 10, displacement = 11 };
    u8 mode{}, rn{};
    u32 value{};
};
// A parallel move: the hardware reads every source at the start of the instruction and writes
// every destination at its end.
struct transfer {
    enum class form : u8 { none, reg, immediate, short_immediate, memory, long_memory, update };
    form kind{};
    u8 reg{}; // long_memory: the LLL pair
    u8 source{};
    bool y{}, load{};
    operand at{}; // memory: where (mode 0-7 on Rn, or absolute); immediate: the value;
};
struct instruction {
    enum class op : u8 {
        nop,
        cache, // PFLUSH/PFLUSHUN/PFREE/PLOCK/PUNLOCK/PLOCKR/PUNLOCKR: illegal with the cache
        illegal, // ILLEGAL: executes as a NOP, then the illegal-instruction exception
        trap, // TRAP / TRAPcc: the trap exception
        debug, // DEBUG / DEBUGcc: debug state
        halt, // WAIT / STOP
        dsp_reset, // RESET: on-chip peripherals return to reset
        rts, rti, enddo,
        brk, // BRKcc: leave the current loop when the condition holds
        jump, // Jcc/JMP/JScc/JSR
        branch, // Bcc/BRA/BScc/BSR
        bit_branch, // JCLR/JSET/JSCLR/JSSET/BRCLR/BRSET/BSCLR/BSSET
        bit_op, // BCLR/BSET/BCHG/BTST
        do_loop, // DO/DOR: count from `at` (space c: 0 X, 1 Y, 3 register or immediate), or
        rep, // REP
        parallel, // data moves beside a data-ALU operation
        move_disp, // MOVE X/Y:(Rn+displacement)
        movec, // MOVE(C)
        movem, // MOVE(M)
        movep, // MOVEP
        lua, // LUA/LEA
        lra, // LRA
        vsl, // VSL: accumulator a's halves to L:`at`, bit b as the low word's new LSB
        alu_imm, // ADD/SUB/CMP/AND/OR/EOR #imm,D: operation a (0 add, 2 or, 3 eor, 4 sub,
        logic_control, // ANDI/ORI #xx, a the register: 0 MR, 1 CCR, 2 COM, 3 EOM
        shift, // ASL/ASR, LSL/LSR
        inc_dec, // INC / DEC
        div, // DIV, source a: 0 X0, 1 Y0, 2 X1, 3 Y1
        norm, // NORM Rn,D
        normf, // NORMF
        clb, // CLB
        merge, // MERGE
        extract, // EXTRACT/EXTRACTU
        insert, // INSERT
        cmpu, // CMPU
        multiply_n, // MPY/MAC/MPYR/MACR (+-)S,#n,D, source a QQ: 0 Y1, 1 X0, 2 Y0, 3 X1
        multiply_imm, // MPYI/MACI/MPYRI/MACRI #xxxx,S,D, source a qq: 0 X0, 1 Y0, 2 X1, 3 Y1
        multiply_su, // MPY/MAC su,uu
        dmac, // DMACss/su/uu
        tcc, // Tcc
    };
    op kind{op::nop};
    u8 a{}, b{}, c{};
    u8 flags{};
    u8 words{1};
    u8 condition{16};
    bool condition_keeps_ccr{}; // parallel IFcc (not .U): the data-ALU operation leaves the CCR
    u32 imm{};
    u32 target{};
    operand at{};
    operand second{};
    alu_operation alu{};
    transfer moves[2]{};
};
std::string disassemble(const instruction &ins, u32 pc);
std::shared_ptr<const std::array<u32, 0x800>> computed_y_rom();
struct core {
    explicit core(kind model = kind::general) : model(model) {}
    kind model;
    u32 reset_control{};
    std::shared_ptr<const std::array<u32, 7264>> encoder_rom;
    u8 host_setup_written{};
    std::array<u32, 4> host_setup{};
    u32 encoder_host_5c{};
    bool encoder_host_5c_written{};
    u32 scratch_table{}, fifo_table{};
    u16 scratch_max_sge{}, fifo_max_sge{};
    struct fifo { u32 base{}, end{}, current{}; };
    std::array<fifo, 6> fifos{}; // four output, two input
    alignas(4096) std::array<u32, 0x1000> x{};
    std::array<u32, 0x1000> program{};
    alignas(4096) std::array<u32, 0x800> y{};
    // The EP's on-chip Y data ROM, Y:800-FFF: the AC-3 encoder's tables, which DirectSound's Dolby
    // Digital overlays read in place: filters, window, transform twiddles, bit allocation, CRC,
    // channel maps. The EP's Y bus decodes 13 address bits: Y RAM is Y:0-FF and the ROM Y:800-FFF,
    // both mirrored every 2000h words. Core writes to the ROM are ignored; DMA does not reach it.
    // The GP has no Y ROM.
    std::shared_ptr<const std::array<u32, 0x800>> y_rom_image;
    std::array<u32, 0x800> y_rom{};
    [[nodiscard]] bool has_y_rom() const { return y_rom_image != nullptr; }
    void load_computed_y_rom();
    alignas(4096) std::array<std::array<u32, 0x400>, 2> mix{}; // GP MIXBUF ping-pong SRAM, shared with the voice processor
    u8 mixbuf_bank{};
    u32 mixbuf_valid_mask{};
    u32 read_mixbuf(u32 index, bool gated) const {
        const u32 bank = __atomic_load_n(&mixbuf_bank, __ATOMIC_ACQUIRE) & 1u;
        if (gated && !(__atomic_load_n(&mixbuf_valid_mask, __ATOMIC_ACQUIRE) & (1u << (index >> 5)))) return 0;
        return mix[bank][index];
    }
    void write_mixbuf(u32 index, u32 value) {
        const u32 bank = __atomic_load_n(&mixbuf_bank, __ATOMIC_ACQUIRE) & 1u;
        mix[bank][index] = value & 0xffffffu;
    }
    void commit_voice_mix(u32 valid_mask, std::span<const u32, 0x400> samples) {
        const u8 next_bank = static_cast<u8>((mixbuf_bank ^ 1u) & 1u);
        auto &bank = mix[next_bank];
        for (u32 bin = 0; bin < 32; ++bin) {
            if (!(valid_mask & (1u << bin))) continue;
            const u32 base = bin * 32;
            for (u32 k = 0; k < 32; ++k) bank[base + k] = samples[base + k] & 0xffffffu;
        }
        __atomic_store_n(&mixbuf_valid_mask, valid_mask, __ATOMIC_RELEASE);
        __atomic_store_n(&mixbuf_bank, next_bank, __ATOMIC_RELEASE);
    }
    u64 program_revision{};
    struct cache_statistics { u64 hits{}, misses{}, replacements{}; } decode_cache_stats;
    enum class fault : u8 { none, opcode, program_address, data_address, stack, mode, bootstrap, dma };
    struct execution {
        // Program control: SR (EMR:MR:CCR), OMR, the loop registers, and the system stack of sixteen
        // 48-bit SSH:SSL entries under SP. Without the stack extension SP is P[3:0] with the stack
        // error (SE, bit 4) and underflow (UF, bit 5) flags; with it (OMR.SEN) SP counts the whole
        // logical stack, SC how many entries are on chip, and EP where spilled entries live.
        u32 pc{}, sr{0xc00300}, omr{}, sp{}, sc{}, sz{}, ep{}, vba{}, la{}, lc{};
        struct stack_entry { u32 ssh{}, ssl{}; };
        std::array<stack_entry, 16> stack{};
        // REP: the repeated instruction, fetched once, and the LC it restores.
        u32 repeat_left{}, repeat_pc{}, repeat_opcode{}, saved_lc{};
        // A call at a loop's end took the loop's step, and a loop still ends there: the call's own step is skipped.
        bool stepped_call{};
        // Exceptions requested by the instruction that just ran, taken when it completes. A taken
        // exception runs its vector's two words in place of the next fetches, a fast interrupt; a JSR
        // among them makes a long interrupt.
        u8 pending_exceptions{};
        u32 vector_pc{}, vector_left{}, resume_pc{};
        u32 illegal_pc{};
        std::array<u64, 4> exceptions_taken{};
        std::array<u32, 4> data{}; // X0,X1,Y0,Y1
        std::array<u32, 8> r{}, n{}, m{};
        std::array<u64, 2> accumulator{}; // 56-bit A/B
        u32 peripheral_status{};
        std::array<u32, 3> processor_control{}; // GP/EP X:FFFFB0..FFFFB2
        u32 serial_status{}; // ESAI SAISR X:FFFFB3, read-only; reset is zero
        u32 encoder_control_ca{}; // Xbox EP X:FFFFCA; stock DSP56362 reserves it
        u64 instructions{}, observed_ticks{}, clock_remainder{};
        bool booted{}, bootstrap_pending{}, frame_wait{}, anchor_pending{};
        u64 booted_at{};
        bool halted{};
        fault stopped{};
        u32 fault_word{};
        execution() { m.fill(0xffffff); }
    } cpu;
    bool load_encoder_rom(std::span<const u8> blob);
    bool bootstrap(void *context, bool (*read)(void *, u32, u8 *, u32));
    struct dma_state {
        u32 next{}, start{}, configuration{}, control{};
        u64 nodes{}, words{};
        bool pending{};
        u64 starts{};
        bool in_flight{};
        u64 done_at{};
    } dma;
    using dma_transfer = bool (*)(void *, bool, u32, u8 *, u32, bool);
    struct dma_observer {
        void *opaque{};
        void (*node)(void *opaque, u32 control, u32 base, u32 size, u32 count, u32 offset, const u32 *words, u32 n){};
        void (*chain_end)(void *opaque){};
    } observer;
    // The words each DMA chunk moves for a buffer, in or out, and how many of them are nonzero,
    // for an owner's diagnostics build to count.
    struct dma_word_counter {
        void *opaque{};
        void (*moved)(void *opaque, bool outward, u32 buffer, u32 words, u32 nonzero){};
    } dma_counter;
    // DirectSound's 24-word parameter block, which the EP's own DMA brings to X:BC0 at the start and
    // every 1536-sample AC-3 frame, says at X:BC2 whether the EP runs its AC-3 encoder overlays, on in
    // both Dolby Surround and Dolby Digital: the only code that reads the EP's Y ROM, Y:800-FC9.
    // Word 0 = 18h, its length. The EP runs DirectSound's Dolby Surround downmix, Lt/Rt on FIFO 0,
    // the analog output; only Dolby Digital's optical output plays FIFO 1. The games' 5.1 is mixed
    // by the GP.
    bool skip_ac3_encoder{};
    u64 ac3_encoder_skips{};
    bool read_dma(u32 address, u32 &value) const;
    bool write_dma(u32 address, u32 value);
    bool run_dma(void *context, dma_transfer transfer);
    // Finishes a chain: RUN clears and EOL latches.
    void retire_dma(bool force = false);
    bool dma_word(u32 address, u32 &value, bool write);
    bool execute_one();
    // The highest-priority pending exception runs its two vector words next.
    void take_exception();
    void report_illegal() const;
    // Ends the innermost hardware loop: LF and FV, then LA and LC, come back from the stack.
    bool end_loop(fault &why);
    // The hardware loop's step, when `next` is the word after the active loop's LA: DO FOREVER counts
    // LC down untested and goes to the loop's top, LC = 1 ends the loop, and any other count goes to
    // the top with LC one lower.
    bool loop_step(u32 &next, fault &why) {
        constexpr u32 sr_sc = 1u << 13, sr_lf = 1u << 15, sr_fv = 1u << 16;
        if (!(cpu.sr & sr_lf) || next != ((cpu.la + 1) & 0xffffff)) return true;
        const u32 lc_mask = cpu.sr & sr_sc ? 0xffff : 0xffffff;
        if (!(cpu.sr & sr_fv) && (cpu.lc & lc_mask) == 1) return end_loop(why);
        cpu.lc = (cpu.lc - 1) & lc_mask;
        next = cpu.stack[cpu.sp & 15].ssh;
        return true;
    }
    bool push_entry(u32 ssh, u32 ssl, fault &why);
    bool pull_entry(u32 &ssh, u32 &ssl, fault &why);
    // RTI: PC and SR from the stack.
    bool return_from_interrupt(u32 &next, fault &why);
    // An SSH read pulls, an SSH write pushes, SR and OMR keep their writable bits.
    bool jit_read_register(u32 code, u32 &value, fault &why);
    bool jit_write_register(u32 code, u32 value, fault &why);
    bool run(u64 limit, u64 &executed);
    template<bool check, bool census> bool run_loop(u64 limit, u64 &executed);
    // The architecture forbids a two-word instruction under REP.
    bool decode(u32 pc, u32 op, bool repeated, instruction &ins, fault &why) const;
    bool decode_parallel(u32 pc, u32 op, bool repeated, instruction &ins, fault &why) const;
    static bool parallel_destinations_legal(const instruction &ins);
    bool execute(const instruction &ins, u32 pc, u32 &next, fault &why);
    bool read_program(u32 address, u32 &value) const;
    static thread_local const std::array<u32, 0x1000> *program_view;
    bool read_data(bool y_space, u32 address, u32 &value) const;
    bool write_data(bool y_space, u32 address, u32 value);
    // The address the GP's data buses decode: Y its low 12 bits, X below the peripherals its low 14.
    static u32 gp_data_address(bool y_space, u32 address) {
        if (y_space) return address & 0xfffu;
        return address < 0xffff80u ? address & 0x3fffu : address;
    }

    // The GP's data addresses below its peripherals that no memory answers: a read there is zero
    // and a write changes nothing.
    static bool past_gp_memory(bool y_space, u32 address) {
        const u32 a = gp_data_address(y_space, address);
        if (y_space) return a >= 0x800u;
        return a >= 0x1000u && !(a >= 0x1400u && a < 0x1800u) && a < 0xffff80u;
    }
    static void note_past_gp_memory(bool y_space, u32 address);
    bool write_program(u32 address, u32 value);
    // Writing processor reset controls does not erase SRAM.
    void reset();
    bool write_reset(u32 value);
    bool read_host_setup(u32 offset, u32 &value) const;
    bool write_host_setup(u32 offset, u32 value);
    bool read_memory(u32 offset, u32 &value) const; // a multiple of 4
    bool write_memory(u32 offset, u32 value);
    // With its reset control zero a DSP's X, Y and P read as zero to the host and take no writes
    // (a console's GP); at 1 they answer. The GP's mix bins are not its memory.
    bool memory_in_reset(u32 offset) const { return !reset_control && !(model == kind::general && offset >= 0x5000 && offset < 0x6000); }
    bool read_fifo(u32 offset, u32 &value) const;
    bool write_fifo(u32 offset, u32 value);
    std::shared_ptr<JIT::state> jit;
    std::bitset<0x1000> jit_code;
    std::bitset<0x1000> jit_changed;
    bool jit_deferring{};
    u32 jit_exit{};
    i64 jit_left{}, jit_entry{}, jit_budget{};
    u64 jit_return{};
    i64 jit_base{};
    u8 jit_why{};
    static constexpr u64 y_window = static_cast<u64>(1) << 26, window_bytes = static_cast<u64>(2) << 26;
    u8 *window{}, *window_unmapped{};
    bool window_tried{};

    template<bool check, bool census> bool jit_run(u64 budget, u64 &executed, u32 &reason);
    void jit_frame_start();
    void jit_program_changed(u32 address);
    void jit_mark_checked(u32 pc);
    void jit_program_words_changed();
    bool jit_compile_now(u32 pc);
    u64 budget_debt{};
    u64 ran_instructions{}, run_calls{}, run_tsc{}, code_tsc{};
#if defined(XBOX_DIAG)
    mutable std::array<u64, 8> host_accesses{};
    void count_host_access(u32 offset, bool write) const {
        const bool gp = model == kind::general;
        u32 area;
        if (gp && ((offset >= 0x3000 && offset < 0x4000) || (offset >= 0x5000 && offset < 0x6000))) area = 1;
        else if (offset < 0x4000) area = 0;
        else if (offset >= 0x6000 && offset < 0x8000) area = 2;
        else if (offset >= 0xa000 && offset < 0xe000) area = 3;
        else return;
        ++host_accesses[area + (write ? 4 : 0)];
    }
#else
    void count_host_access(u32, bool) const {}
#endif
    struct host_word { u64 reads{}, writes{}, changes{}; u32 first{}, last{}; bool seen{}; };
    mutable std::map<u32, host_word> host_words;
    mutable std::vector<std::array<u32, 3>> host_order;
    mutable u64 host_count{};
    static bool host_logging();
    void note_host_access(u32 offset, bool write, u32 value) const {
        if (!host_logging()) return;
        auto &w = host_words[offset];
        if (write) ++w.writes;
        else ++w.reads;
        if (!w.seen) {
            w.first = value;
            w.seen = true;
        } else if (value != w.last) ++w.changes;
        w.last = value;
        if (host_order.size() < 4096) host_order.push_back({offset | (write ? 0x80000000u : 0), value, static_cast<u32>(host_count)});
        ++host_count;
    }
    u32 census_second{};
    std::vector<std::array<u32, 2>> program_changes;
    void note_program_change(u32 words, u32 regions) {
        if (program_changes.size() <= census_second) program_changes.resize(census_second + 1);
        program_changes[census_second][0] += words;
        program_changes[census_second][1] += regions;
    }
private:
    struct decode_cache_entry {
        instruction decoded{};
        u32 opcode{}, extension{};
        bool valid{};
    };
    static constexpr u32 decode_cache_words = 0x1d19;
    std::vector<decode_cache_entry> decode_cache;
    decode_cache_entry repeat_decode_cache{};
    u32 repeat_decode_pc{};
    bool decode_cached(u32 pc, u32 op, bool repeated, instruction &ins, fault &why);
    void restore_encoder_rom();
};
}
