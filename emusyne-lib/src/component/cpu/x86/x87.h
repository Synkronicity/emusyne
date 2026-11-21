#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

#include "helpers/int.h"

extern "C" {
#include "vendor/softfloat/jocasta_softfloat_platform.h"
#include "vendor/softfloat/milieu.h"
#include "vendor/softfloat/softfloat.h"
flag floatx80_is_nan(floatx80 a);
}
#undef INLINE

namespace X87 {

enum sw_bits {
    SW_IE = 0x0001,
    SW_DE = 0x0002,
    SW_ZE = 0x0004,
    SW_OE = 0x0008,
    SW_UE = 0x0010,
    SW_PE = 0x0020,
    SW_SF = 0x0040, // stack fault; always accompanied by IE, C1 gives the direction
    SW_ES = 0x0080,
    SW_C0 = 0x0100,
    SW_C1 = 0x0200,
    SW_C2 = 0x0400,
    SW_C3 = 0x4000,
    SW_B = 0x8000,
};

enum tag_kinds { TAG_valid, TAG_zero, TAG_special, TAG_empty };

// index order matches the modrm reg field of the D8/DC memory arithmetic groups; the DC/DE
// register forms swap sub<->subr and div<->divr.
enum arith_ops { OP_add, OP_mul, OP_cmp, OP_cmpp, OP_sub, OP_subr, OP_div, OP_divr };

struct core {
    union value {
        f64 d;
        floatx80 x;
    };

#if defined(PC_CI_RUNTIME_PROFILES)
    struct profile_state {
        u64 instructions{};
        u64 escapes[8][256]{};
        u64 precision[4]{};
        u64 rounding[4]{};
        u64 exception_masks[64]{};
        u64 host_arith_hits{};
        u64 host_arith_fallbacks{};
        u64 host_compare_hits{};
        u64 host_compare_fallbacks{};
        u64 host_control_checks{};
        u64 host_control_updates{};
    };
#endif

    floatx80 st[8]{};
    f64 st_d[8]{};
    f32 st_f[8]{};
    u8 native_wide_mask{};
    // MM0..MM7 are the low 64 bits of physical x87 R0..R7; TOP is irrelevant.
    u8 mmx_raw_mask{};
    u64 mmx[8]{};
    u8 reserved_after_mmx{};
    u8 tag[8]{TAG_empty, TAG_empty, TAG_empty, TAG_empty, TAG_empty, TAG_empty, TAG_empty, TAG_empty};
    u16 cw{0x037F};
    u16 sw{};
    u8 top{};
    u8 host_fpu_enabled : 1 {1};
    enum : u8 { EXACT = 0, GUARDED_HOST = 1, HOST_DOUBLE = 2, DIRECT_HARDWARE = 3 };
    [[nodiscard]] static constexpr bool host_simd_semantics(u8 selected) {
        return selected == GUARDED_HOST || selected == DIRECT_HARDWARE;
    }
    u8 mode : 7 {2};
    enum : u8 { NATIVE_MIXED = 0, NATIVE_FP64 = 1, NATIVE_FP32 = 2 };
    enum : u8 { NOTE_PACKED = 0, NOTE_NONE = 1 };
    inline static u8 default_native_precision{NATIVE_FP32};
    inline static u8 default_note_publication{NOTE_PACKED};
    static u8 parse_native_precision(const char *v, u8 fallback = NATIVE_FP32) {
        if (!v || !*v) return fallback;
        if (!std::strcmp(v, "mixed") || !std::strcmp(v, "0")) return NATIVE_MIXED;
        if (!std::strcmp(v, "64") || !std::strcmp(v, "double") || !std::strcmp(v, "1"))
            return NATIVE_FP64;
        if (!std::strcmp(v, "32") || !std::strcmp(v, "float") || !std::strcmp(v, "2"))
            return NATIVE_FP32;
        return fallback;
    }

    static void set_default_native_precision(const char *v) {
        default_native_precision = parse_native_precision(v, NATIVE_FP32);
    }

    static bool parse_note_publication(const char *v, u8 &out) {
        if (!v || !*v) return false;
        if (!std::strcmp(v, "packed") || !std::strcmp(v, "0")) {
            out = NOTE_PACKED;
            return true;
        }
        if (!std::strcmp(v, "none") || !std::strcmp(v, "1")) {
            out = NOTE_NONE;
            return true;
        }
        return false;
    }

    static void set_default_note_publication(const char *v) {
        u8 parsed{};
        if (!parse_note_publication(v, parsed)) {
            std::fprintf(stderr,
                         "invalid x87 note-publication policy '%s' (expected packed or none)\n",
                         v ? v : "");
            std::abort();
        }
        default_note_publication = parsed;
    }
    u8 native_precision{default_native_precision};
    u8 host_rounding_applied{};
    bool host_control_valid{};
    bool host_control_pending{};
    alignas(8) u32 ins_off{};
    u16 ins_sel{};
    u16 opcode{}; // low 11 bits of the ESC instruction, reported by FSTENV/FSAVE
    u32 data_off{};
    u16 data_sel{};
    u16 data_reserved{};
#if defined(PC_CI_RUNTIME_PROFILES)
    std::unique_ptr<profile_state> profile_data{};
#endif

    [[nodiscard]] bool native_float_bank() const {
        return mode == 2 && native_precision == NATIVE_FP32;
    }

    [[nodiscard]] u32 effective_native_precision() const {
        if (native_precision == NATIVE_FP32) return 0;
        if (native_precision == NATIVE_FP64) return 2;
        return (cw >> 8) & 3;
    }

    [[nodiscard]] f64 native_bank_get(u32 p) const {
        return native_precision == NATIVE_FP32 && !(native_wide_mask & (1u << p))
            ? static_cast<f64>(st_f[p]) : st_d[p];
    }

    [[nodiscard]] bool native_bank_wide(u32 p) const {
        return native_precision != NATIVE_FP64 && (native_wide_mask & (1u << p));
    }

    void native_bank_set(u32 p, f64 v, bool wide = false) {
        if (native_precision == NATIVE_FP32) {
            if (wide) {
                st_d[p] = v;
                native_wide_mask |= static_cast<u8>(1u << p);
            } else {
                ensure_host_control();
                st_f[p] = static_cast<f32>(v);
                native_wide_mask &= static_cast<u8>(~(1u << p));
            }
        }
        else {
            st_d[p] = v;
            const f64 narrowed = static_cast<f64>(static_cast<f32>(v));
            const bool loses_bits = std::bit_cast<u64>(narrowed) != std::bit_cast<u64>(v);
            if (native_precision == NATIVE_MIXED && loses_bits)
                native_wide_mask |= static_cast<u8>(1u << p);
            else
                native_wide_mask &= static_cast<u8>(~(1u << p));
        }
    }

    [[gnu::always_inline, nodiscard]] bool try_native_fp32_push(u32 bits) {
        if (!native_float_bank()) return false;
        const u32 exponent = bits & 0x7F800000u;
        const u32 fraction = bits & 0x007FFFFFu;
        if (exponent == 0x7F800000u || (exponent == 0 && fraction != 0)) return false;
        const u32 p = (top - 1) & 7;
        if (tag[p] != TAG_empty) return false;
        top = static_cast<u8>(p);
        mmx_raw_mask &= static_cast<u8>(~(1u << p));
        st_f[p] = native_f32(bits);
        native_wide_mask &= static_cast<u8>(~(1u << p));
        tag[p] = exponent == 0 ? TAG_zero : TAG_valid;
        sw &= ~static_cast<u16>(SW_C1); // a load
        return true;
    }

    [[gnu::always_inline, nodiscard]] bool try_native_fp32_mul(u32 bits) {
        if (!native_float_bank() || empty(0) || native_bank_wide(top) ||
            (mmx_raw_mask & (1u << top))) return false;
        const u32 b_exponent = bits & 0x7F800000u;
        const u32 b_fraction = bits & 0x007FFFFFu;
        if (b_exponent == 0x7F800000u || (b_exponent == 0 && b_fraction != 0)) return false;

        ensure_host_control();
        const f32 a = st_f[top];
        const u32 a_bits = native_bits(a);
        const u32 a_exponent = a_bits & 0x7F800000u;
        const u32 a_fraction = a_bits & 0x007FFFFFu;
        if (a_exponent == 0x7F800000u || (a_exponent == 0 && a_fraction != 0)) return false;

        const f32 result = a * native_f32(bits);
        const u32 result_bits = native_bits(result);
        if ((result_bits & 0x7F800000u) == 0 && (result_bits & 0x007FFFFFu) != 0) return false;
        sw &= ~static_cast<u16>(SW_C1);
        st_f[top] = result;
        const u32 result_exponent = result_bits & 0x7F800000u;
        tag[top] = (result_bits & 0x7FFFFFFFu) == 0 ? TAG_zero
                   : result_exponent == 0x7F800000u        ? TAG_special : TAG_valid;
        return true;
    }

    [[gnu::always_inline, nodiscard]] bool try_native_fp32_addsub(u32 op, u32 bits) {
        if (!native_float_bank() || empty(0) || native_bank_wide(top) ||
            (mmx_raw_mask & (1u << top))) return false;
        if (op != OP_add && op != OP_sub) return false;
        const u32 b_exponent = bits & 0x7F800000u;
        const u32 b_fraction = bits & 0x007FFFFFu;
        if (b_exponent == 0x7F800000u || (b_exponent == 0 && b_fraction != 0)) return false;

        ensure_host_control();
        const f32 a = st_f[top];
        const u32 a_bits = native_bits(a);
        const u32 a_exponent = a_bits & 0x7F800000u;
        const u32 a_fraction = a_bits & 0x007FFFFFu;
        if (a_exponent == 0x7F800000u || (a_exponent == 0 && a_fraction != 0)) return false;

        const f32 b = native_f32(bits);
        const f32 result = op == OP_add ? a + b : a - b;
        const u32 result_bits = native_bits(result);
        // Cancellation can produce a subnormal from two normal operands.
        if ((result_bits & 0x7F800000u) == 0 && (result_bits & 0x007FFFFFu) != 0) return false;
        sw &= ~static_cast<u16>(SW_C1);
        st_f[top] = result;
        const u32 result_exponent = result_bits & 0x7F800000u;
        tag[top] = (result_bits & 0x7FFFFFFFu) == 0 ? TAG_zero
                   : result_exponent == 0x7F800000u        ? TAG_special : TAG_valid;
        return true;
    }

    [[gnu::always_inline, nodiscard]] bool try_native_fp32_store(u32 &bits) {
        if (!native_float_bank() || empty(0) || native_bank_wide(top) ||
            (mmx_raw_mask & (1u << top))) return false;
        const u32 candidate = native_bits(st_f[top]);
        const u32 exponent = candidate & 0x7F800000u;
        const u32 fraction = candidate & 0x007FFFFFu;
        if (exponent == 0x7F800000u || (exponent == 0 && fraction != 0)) return false;
        sw &= ~static_cast<u16>(SW_C1);
        bits = candidate;
        return true;
    }

    void set_native_precision(u8 p) {
        if (p > NATIVE_FP32) p = NATIVE_MIXED;
        if (p == native_precision) return;
        if (p == NATIVE_FP32) ensure_host_control();
        if (mode == 2) {
            if (native_precision == NATIVE_FP32) {
                f64 next[8];
                for (u32 i = 0; i < 8; i++)
                    next[i] = (mmx_raw_mask & (1u << i)) ? 0.0 : native_bank_get(i);
                std::memcpy(st_d, next, sizeof(next));
            } else if (p == NATIVE_FP32) {
                f32 next[8];
                for (u32 i = 0; i < 8; i++)
                    next[i] = (mmx_raw_mask & (1u << i)) ? 0.0f : static_cast<f32>(st_d[i]);
                std::memcpy(st_f, next, sizeof(next));
            }
        }
        native_precision = p;
        native_wide_mask = 0;
        if (mode == 2 && p == NATIVE_MIXED) {
            for (u32 i = 0; i < 8; i++)
                if (!(mmx_raw_mask & (1u << i))) native_bank_set(i, st_d[i]);
        }
    }

    void set_mode(u8 m) {
#if !defined(EMUSYNE_X64_PARA)
        if (m == DIRECT_HARDWARE) m = GUARDED_HOST;
#endif
        if (mode == m) {
            enable_host_fpu(m >= 1);
            return;
        }
        if (mode == 2) {
            for (u32 i = 0; i < 8; i++)
                if (!(mmx_raw_mask & (1u << i))) st[i] = from_dbl(native_bank_get(i));
        } else if (m == 2) {
            for (u32 i = 0; i < 8; i++)
                if (!(mmx_raw_mask & (1u << i))) native_bank_set(i, to_dbl(st[i]));
        }
        mode = m;
        enable_host_fpu(m >= 1);
    }

    [[nodiscard]] static f64 to_dbl(floatx80 v) { return static_cast<f64>(to_ld(v)); }
    [[nodiscard]] static floatx80 from_dbl(f64 d) { return from_ld(d); }
    [[nodiscard]] static value dv(f64 d) { value v{}; v.d = d; return v; }
    [[nodiscard]] static value xv(floatx80 x) { value v{}; v.x = x; return v; }
    [[nodiscard]] value from_x80(floatx80 x) const {
        return mode == 2 ? dv(to_dbl(x)) : xv(x);
    }

    [[nodiscard]] floatx80 to_x80(value v) const {
        return mode == 2 ? from_dbl(v.d) : v.x;
    }

#if defined(PC_CI_RUNTIME_PROFILES)
    void enable_profile(bool enabled = true) {
        if (enabled && !profile_data) profile_data = std::make_unique<profile_state>();
        else if (!enabled) profile_data.reset();
    }

    template<u64 profile_state::*Counter>
    [[gnu::always_inline]] void profile_increment() {
        if (profile_data) ++(profile_data.get()->*Counter);
    }
#endif
    void enable_host_fpu(bool enabled = true) {
        host_fpu_enabled = enabled;
        if (enabled) apply_host_control();
        else {
            host_control_valid = false;
            host_control_pending = false;
        }
    }

    [[nodiscard]] bool host_control_dirty() const {
        return host_control_pending;
    }

    [[gnu::always_inline]] void ensure_host_control() {
        if (host_control_dirty()) apply_host_control();
    }

    // x87 RC order is nearest/down/up/chop; ARM FPCR swaps the down/up encodings.
    void apply_host_control() {
        if (!host_fpu_enabled) return;
#if defined(PC_CI_RUNTIME_PROFILES)
        profile_increment<&profile_state::host_control_checks>();
#endif
        const u32 rounding = (cw >> 10) & 3;
#if defined(__aarch64__)
        static constexpr u32 arm_rounding[4] = {0, 2, 1, 3};
        const u64 desired = static_cast<u64>(arm_rounding[rounding]) << 22;
        u64 current;
        asm volatile("mrs %0, fpcr" : "=r"(current));
        if (current != desired) {
            asm volatile("msr fpcr, %0" : : "r"(desired));
#if defined(PC_CI_RUNTIME_PROFILES)
            profile_increment<&profile_state::host_control_updates>();
#endif
        }
#elif defined(__x86_64__) || defined(__i386__)
        u32 mxcsr;
        asm volatile("stmxcsr %0" : "=m"(mxcsr));
        const u32 desired = (mxcsr & ~((3u << 13) | (1u << 15) | (1u << 6))) |
                            (rounding << 13);
        if (mxcsr != desired) {
            asm volatile("ldmxcsr %0" : : "m"(desired));
#if defined(PC_CI_RUNTIME_PROFILES)
            profile_increment<&profile_state::host_control_updates>();
#endif
        }
#else
        static constexpr i32 native_rounding[4] = {
            FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO,
        };
        if (std::fegetround() != native_rounding[rounding]) {
            std::fesetround(native_rounding[rounding]);
#if defined(PC_CI_RUNTIME_PROFILES)
            profile_increment<&profile_state::host_control_updates>();
#endif
        }
#endif
        host_rounding_applied = static_cast<u8>(rounding);
        host_control_valid = true;
        host_control_pending = false;
    }

    // MXCSR.RC: same nearest/down/up/chop order
    bool apply_sse_rounding(u32 rounding) {
#if defined(__aarch64__)
        if (!host_fpu_enabled) return false;
        rounding &= 3;
        static constexpr u32 arm_rounding[4] = {0, 2, 1, 3};
        const u64 desired = static_cast<u64>(arm_rounding[rounding]) << 22;
        u64 current;
        asm volatile("mrs %0, fpcr" : "=r"(current));
        if (current != desired) asm volatile("msr fpcr, %0" : : "r"(desired));
        host_rounding_applied = static_cast<u8>(rounding);
        host_control_valid = true;
        host_control_pending = rounding != ((cw >> 10) & 3u);
        return true;
#else
        return false;
#endif
    }

    // A signal handler has its own ambient FP state; sigreturn restores the interrupted
    // state, not any FPCR/MXCSR changes made here.
    struct scoped_reconstruction_control {
        core &fpu;
        bool active, valid, pending;
        u8 applied;
#if defined(__aarch64__)
        u64 ambient{};
#elif defined(__x86_64__) || defined(__i386__)
        u32 ambient{};
#else
        std::fenv_t ambient{};
#endif
        scoped_reconstruction_control(core &c, bool needed)
            : fpu(c), active(needed && c.host_fpu_enabled), valid(c.host_control_valid),
              pending(c.host_control_pending), applied(c.host_rounding_applied) {
            if (!active) return;
#if defined(__aarch64__)
            asm volatile("mrs %0, fpcr" : "=r"(ambient) : : "memory");
#elif defined(__x86_64__) || defined(__i386__)
            asm volatile("stmxcsr %0" : "=m"(ambient) : : "memory");
#else
            std::fegetenv(&ambient);
#endif
            fpu.apply_host_control();
        }

        ~scoped_reconstruction_control() {
            if (!active) return;
            fpu.host_control_valid = valid;
            fpu.host_control_pending = pending;
            fpu.host_rounding_applied = applied;
#if defined(__aarch64__)
            asm volatile("msr fpcr, %0" : : "r"(ambient) : "memory");
#elif defined(__x86_64__) || defined(__i386__)
            asm volatile("ldmxcsr %0" : : "m"(ambient) : "memory");
#else
            std::fesetenv(&ambient);
#endif
        }
        scoped_reconstruction_control(const scoped_reconstruction_control &) = delete;
        scoped_reconstruction_control &operator=(const scoped_reconstruction_control &) = delete;
    };

#if defined(PC_CI_RUNTIME_PROFILES)
    void profile_instruction(u8 op, u8 modrm) {
        if (!profile_data) return;
        profile_data->instructions++;
        profile_data->escapes[op & 7][modrm]++;
        profile_data->precision[(cw >> 8) & 3]++;
        profile_data->rounding[(cw >> 10) & 3]++;
        profile_data->exception_masks[cw & 0x3F]++;
    }
#endif

#if defined(PC_CI_RUNTIME_PROFILES)
    void dump_profile() const {
        if (!profile_data) return;
        std::printf("\n[x87-profile] instructions=%llu",
                    static_cast<unsigned long long>(profile_data->instructions));
        std::printf("\n[x87-profile] precision 24=%llu reserved=%llu 53=%llu 64=%llu",
                    static_cast<unsigned long long>(profile_data->precision[0]),
                    static_cast<unsigned long long>(profile_data->precision[1]),
                    static_cast<unsigned long long>(profile_data->precision[2]),
                    static_cast<unsigned long long>(profile_data->precision[3]));
        std::printf("\n[x87-profile] rounding nearest=%llu down=%llu up=%llu chop=%llu",
                    static_cast<unsigned long long>(profile_data->rounding[0]),
                    static_cast<unsigned long long>(profile_data->rounding[1]),
                    static_cast<unsigned long long>(profile_data->rounding[2]),
                    static_cast<unsigned long long>(profile_data->rounding[3]));
        std::printf("\n[x87-profile] exception masks all=%llu other=%llu",
                    static_cast<unsigned long long>(profile_data->exception_masks[0x3F]),
                    static_cast<unsigned long long>(
                        profile_data->instructions - profile_data->exception_masks[0x3F]));
        std::printf("\n[x87-profile] host arithmetic hit=%llu fallback=%llu compare hit=%llu "
                    "fallback=%llu control checks=%llu updates=%llu",
                    static_cast<unsigned long long>(profile_data->host_arith_hits),
                    static_cast<unsigned long long>(profile_data->host_arith_fallbacks),
                    static_cast<unsigned long long>(profile_data->host_compare_hits),
                    static_cast<unsigned long long>(profile_data->host_compare_fallbacks),
                    static_cast<unsigned long long>(profile_data->host_control_checks),
                    static_cast<unsigned long long>(profile_data->host_control_updates));

        bool emitted[8][256]{};
        for (u32 rank = 0; rank < 32; rank++) {
            u64 best_count = 0;
            u32 best_escape = 0;
            u32 best_modrm = 0;
            for (u32 escape = 0; escape < 8; escape++) {
                for (u32 modrm = 0; modrm < 256; modrm++) {
                    const u64 count = profile_data->escapes[escape][modrm];
                    if (!emitted[escape][modrm] && count > best_count) {
                        best_count = count;
                        best_escape = escape;
                        best_modrm = modrm;
                    }
                }
            }
            if (!best_count) break;
            emitted[best_escape][best_modrm] = true;
            std::printf("\n[x87-profile] %02X %02X %llu",
                        0xD8u + best_escape, best_modrm,
                        static_cast<unsigned long long>(best_count));
        }
        std::printf("\n");
    }
#endif

    // the 387 drops the reserved control bits and always reads bit 6 back as 1
    void set_cw(u16 v) {
        cw = static_cast<u16>((v & ~0xE0C0u) | 0x0040u);
        reeval_es();
        host_control_pending = host_fpu_enabled &&
            (!host_control_valid || host_rounding_applied != ((cw >> 10) & 3));
    }

    // FNINIT, and the tail of FSAVE, empties the stack but does NOT scrub the register data;
    // a following FSAVE still stores whatever bytes were there.
    void init() {
        sw = 0;
        set_cw(0x037F);
        top = 0;
        for (u32 i = 0; i < 8; i++) tag[i] = TAG_empty;
        opcode = 0;
        ins_off = data_off = 0;
        ins_sel = data_sel = 0;
        data_reserved = 0;
    }

    void reset() {
        init();
        mmx_raw_mask = 0;
        native_wide_mask = 0;
        for (u32 i = 0; i < 8; i++) {
            st[i] = packFloatx80(0, 0, 0);
            native_bank_set(i, 0.0);
            mmx[i] = 0;
        }
    }

    [[nodiscard]] u16 status() const { return static_cast<u16>((sw & 0xC7FF) | (static_cast<u16>(top) << 11)); }
    void set_status(u16 v) {
        sw = v & 0xC7FF;
        top = (v >> 11) & 7;
    }

    [[nodiscard]] u16 tag_word() const {
        u16 r = 0;
        for (u32 i = 0; i < 8; i++) r = static_cast<u16>(r | (static_cast<u16>(tag[i] & 3) << (i * 2)));
        return r;
    }

    // The tag word as the hardware's FSTENV/FSAVE store it (SDM Vol. 3: the 32-bit x87 FPUs
    // examine each non-empty register): its contents' class, whatever a loaded tag word or an MMX
    // instruction left there (an MMX register's 0xFFFF exponent is special). Only empty versus
    // non-empty comes from the tags themselves.
    [[nodiscard]] u16 content_tag_word() const {
        u16 r = 0;
        for (u32 i = 0; i < 8; i++) {
            u16 t = TAG_empty;
            if (tag[i] != TAG_empty) {
                const floatx80 x = raw_physical(i);
                const u32 e = x.high & 0x7FFF;
                t = e == 0                            ? (x.low == 0 ? TAG_zero : TAG_special)
                  : (e == 0x7FFF || !(x.low >> 63)) ? TAG_special : TAG_valid;
            }
            r = static_cast<u16>(r | (t << (i * 2)));
        }
        return r;
    }

    void set_tag_word(u16 v) {
        for (u32 i = 0; i < 8; i++) tag[i] = (v >> (i * 2)) & 3;
    }

    [[nodiscard]] bool pending() const { return (sw & SW_ES) != 0; }
    // An unmasked invalid-operation, denormal-operand or divide-by-zero exception, raised by the
    // instruction running, leaves the destination and the stack as they were, for the handler.
    // Overflow, underflow and precision do not.
    [[nodiscard]] bool precomputation_unmasked() const {
        return (sw & ~cw & (SW_IE | SW_DE | SW_ZE)) != 0;
    }

    void raise(u16 exc) {
        sw |= exc;
        // only bits 0-5 are maskable; SF rides along with IE and is not itself masked
        if ((exc & 0x3F) & ~static_cast<u16>(cw & 0x3F)) sw |= SW_ES | SW_B;
    }

    // FLDCW/FLDENV can unmask an already-latched exception, or mask the one that is asserting
    void reeval_es() {
        if (sw & 0x3F & ~static_cast<u16>(cw & 0x3F)) sw |= SW_ES | SW_B;
        else sw &= ~static_cast<u16>(SW_ES | SW_B);
    }

    void fold() {
        u16 f = static_cast<u16>(float_exception_flags) & 0x3F;
        if (f) raise(f);
    }

    // PC 01 is reserved: the 387 treats it as extended.
    void apply_control() const {
        static const int8 rc_map[4] = {float_round_nearest_even, float_round_down, float_round_up, float_round_to_zero};
        static const int8 pc_map[4] = {32, 80, 64, 80};
        float_rounding_mode = rc_map[(cw >> 10) & 3];
        floatx80_rounding_precision = pc_map[(cw >> 8) & 3];
        float_exception_flags = 0;
    }

    static floatx80 indefinite() { return packFloatx80(1, 0x7FFF, 0xC000000000000000ULL); }
    static bool is_nan(floatx80 v) { return (v.high & 0x7FFF) == 0x7FFF && (v.low << 1) != 0; }
    // The x87's result for operands a and b when at least one is a NaN, Intel SDM vol. 1,
    // 4.8.3.5: it is always quiet; a QNaN beats an SNaN, and between two NaNs of the same kind
    // the larger significand wins, the positive one on a tie. Operand order never matters.
    static floatx80 pick_nan(floatx80 a, floatx80 b) {
        floatx80 r = a;
        if (!is_nan(a)) r = b;
        else if (is_nan(b)) {
            const bool a_quiet = (a.low & 0x4000000000000000ULL) != 0;
            const bool b_quiet = (b.low & 0x4000000000000000ULL) != 0;
            if (a_quiet != b_quiet) r = a_quiet ? a : b;
            else if (a.low != b.low) r = a.low > b.low ? a : b;
            else if (a.high & 0x8000) r = b;
        }
        r.low |= 0xC000000000000000ULL;
        return r;
    }

    // The x87 delivers the indefinite QNaN only when no operand was a NaN; an operand NaN keeps
    // its payload even when that is all ones.
    static floatx80 fix_nan(floatx80 r, floatx80 a, floatx80 b) {
        if ((r.high & 0x7FFF) != 0x7FFF || (r.low << 1) == 0) return r;
        return is_nan(a) || is_nan(b) ? pick_nan(a, b) : indefinite();
    }

    // an x87 source operand that is denormal raises DE regardless of what the operation does
    void note_denormal(floatx80 v) {
        if ((v.high & 0x7FFF) == 0 && v.low != 0) raise(SW_DE);
    }

    static floatx80 zero(bool neg) { return packFloatx80(neg, 0, 0); }
    static floatx80 infinity(bool neg) { return packFloatx80(neg, 0x7FFF, 0x8000000000000000ULL); }
    [[nodiscard]] value indefinite_value() const {
        return mode == 2 ? dv(std::numeric_limits<f64>::quiet_NaN()) : xv(indefinite());
    }

    [[nodiscard]] value zero_value(bool neg) const {
        return mode == 2 ? dv(std::copysign(0.0, neg ? -1.0 : 1.0)) : xv(zero(neg));
    }

    [[nodiscard]] value infinity_value(bool neg) const {
        const f64 d = neg ? -std::numeric_limits<f64>::infinity()
                             : std::numeric_limits<f64>::infinity();
        return mode == 2 ? dv(d) : xv(infinity(neg));
    }

    [[nodiscard]] value negate(value v) const {
        if (mode == 2) v.d = -v.d;
        else v.x.high ^= 0x8000;
        return v;
    }

    [[nodiscard]] value absolute(value v) const {
        if (mode == 2) v.d = std::fabs(v.d);
        else v.x.high &= 0x7FFF;
        return v;
    }

    static f32 native_f32(u32 bits) {
        f32 value;
        std::memcpy(&value, &bits, sizeof value);
        return value;
    }

    static f64 native_f64(u64 bits) {
        f64 value;
        std::memcpy(&value, &bits, sizeof value);
        return value;
    }

    static u32 native_bits(f32 value) {
        u32 bits;
        std::memcpy(&bits, &value, sizeof bits);
        return bits;
    }

    static u64 native_bits(f64 value) {
        u64 bits;
        std::memcpy(&bits, &value, sizeof bits);
        return bits;
    }

    static bool native_is_signaling_nan(f64 value) {
        const u64 bits = native_bits(value);
        return (bits & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL &&
               (bits & 0x000FFFFFFFFFFFFFULL) != 0 &&
               (bits & 0x0008000000000000ULL) == 0;
    }

    static floatx80 exact_from_f32(u32 bits) {
        const bool sign = (bits >> 31) != 0;
        const u32 exponent = (bits >> 23) & 0xFF;
        const u32 fraction = bits & 0x7FFFFF;
        if (!exponent) return zero(sign);
        return packFloatx80(sign, exponent - 127 + 16383,
                            (0x800000ULL | fraction) << 40);
    }

    static floatx80 exact_from_f64(u64 bits) {
        const bool sign = (bits >> 63) != 0;
        const u32 exponent = static_cast<u32>((bits >> 52) & 0x7FF);
        const u64 fraction = bits & 0xFFFFFFFFFFFFFULL;
        if (!exponent) return zero(sign);
        return packFloatx80(sign, exponent - 1023 + 16383,
                            (0x10000000000000ULL | fraction) << 11);
    }

    static bool exact_to_f32(floatx80 value, u32 &bits) {
        const bool sign = (value.high & 0x8000) != 0;
        const u32 exponent = value.high & 0x7FFF;
        if (!exponent && !value.low) {
            bits = static_cast<u32>(sign) << 31;
            return true;
        }
        const i32 native_exponent = static_cast<i32>(exponent) - 16383 + 127;
        if (exponent == 0x7FFF || !(value.low >> 63) ||
            native_exponent <= 0 || native_exponent >= 0xFF ||
            (value.low & ((1ULL << 40) - 1)))
            return false;
        bits = (static_cast<u32>(sign) << 31) |
               (static_cast<u32>(native_exponent) << 23) |
               static_cast<u32>((value.low >> 40) & 0x7FFFFF);
        return true;
    }

    static bool exact_to_f64(floatx80 value, u64 &bits) {
        const bool sign = (value.high & 0x8000) != 0;
        const u32 exponent = value.high & 0x7FFF;
        if (!exponent && !value.low) {
            bits = static_cast<u64>(sign) << 63;
            return true;
        }
        const i32 native_exponent = static_cast<i32>(exponent) - 16383 + 1023;
        if (exponent == 0x7FFF || !(value.low >> 63) ||
            native_exponent <= 0 || native_exponent >= 0x7FF ||
            (value.low & ((1ULL << 11) - 1)))
            return false;
        bits = (static_cast<u64>(sign) << 63) |
               (static_cast<u64>(native_exponent) << 52) |
               ((value.low >> 11) & 0xFFFFFFFFFFFFFULL);
        return true;
    }

    static floatx80 exact_from_i64(i64 value) {
        if (!value) return zero(false);
        const bool sign = value < 0;
        const u64 magnitude = sign ? 0 - static_cast<u64>(value)
                                   : static_cast<u64>(value);
        const u32 shift = std::countl_zero(magnitude);
        return packFloatx80(sign, 16383 + 63 - shift, magnitude << shift);
    }

    bool host_arith(u32 op, floatx80 a, floatx80 b, floatx80 &result) {
        if (!host_fpu_enabled || (cw & 0x3F) != 0x3F || ((cw >> 10) & 3))
            return false;
        const u32 precision = (cw >> 8) & 3;
        if (precision == 0) {
            u32 a_bits, b_bits;
            if (!exact_to_f32(a, a_bits) || !exact_to_f32(b, b_bits))
                return false;
            const f32 av = native_f32(a_bits);
            const f32 bv = native_f32(b_bits);
            f32 native_result;
            switch (op) {
                case OP_add: native_result = av + bv; break;
                case OP_mul: native_result = av * bv; break;
                case OP_sub: native_result = av - bv; break;
                case OP_subr: native_result = bv - av; break;
                case OP_div: native_result = av / bv; break;
                default: native_result = bv / av; break;
            }
            const i32 kind = std::fpclassify(native_result);
            if (kind == FP_INFINITE || kind == FP_NAN || kind == FP_SUBNORMAL)
                return false;
            if (kind == FP_ZERO && av != 0.0f && bv != 0.0f) {
                const bool exact_cancel = op == OP_add ? av == -bv
                                        : op == OP_sub                     ? av == bv
                                        : op == OP_subr && av == bv;
                if (!exact_cancel) return false;
            }
            result = exact_from_f32(native_bits(native_result));
            return true;
        }
        if (precision == 2) {
            u64 a_bits, b_bits;
            if (!exact_to_f64(a, a_bits) || !exact_to_f64(b, b_bits))
                return false;
            const f64 av = native_f64(a_bits);
            const f64 bv = native_f64(b_bits);
            f64 native_result;
            switch (op) {
                case OP_add: native_result = av + bv; break;
                case OP_mul: native_result = av * bv; break;
                case OP_sub: native_result = av - bv; break;
                case OP_subr: native_result = bv - av; break;
                case OP_div: native_result = av / bv; break;
                default: native_result = bv / av; break;
            }
            const i32 kind = std::fpclassify(native_result);
            if (kind == FP_INFINITE || kind == FP_NAN || kind == FP_SUBNORMAL)
                return false;
            if (kind == FP_ZERO && av != 0.0 && bv != 0.0) {
                const bool exact_cancel = op == OP_add ? av == -bv
                                        : op == OP_sub                     ? av == bv
                                        : op == OP_subr && av == bv;
                if (!exact_cancel) return false;
            }
            result = exact_from_f64(native_bits(native_result));
            return true;
        }
        return false;
    }

    // FLD<const> values: the nearest doubles, whatever RC is.
    static constexpr f64 native_constants[7] = {
        1.0, 3.32192809488736234787, 1.44269504088896340736,
        3.14159265358979323846, 0.30102999566398119521,
        0.69314718055994530942, 0.0,
    };
    // The seven FLD<const> values, in D9 E8..EE order. The constant ROM is wider than the register,
    // so the delivered value moves by one ULP with the rounding mode: log2(10) rounds up under RC=up,
    // and log2(e)/pi/log10(2)/ln(2) round down under RC=down or RC=chop. 1.0 and 0.0 are exact.
    value constant(u32 i) const {
        if (mode == 2) return dv(native_constants[i]);
        static const u16 hi[7] = {0x3FFF, 0x4000, 0x3FFF, 0x4000, 0x3FFD, 0x3FFE, 0x0000};
        static const u64 lo[7] = {0x8000000000000000ULL, 0xD49A784BCD1B8AFEULL, 0xB8AA3B295C17F0BCULL,
                                  0xC90FDAA22168C235ULL, 0x9A209A84FBCFF799ULL, 0xB17217F7D1CF79ACULL, 0};
        u32 rc = (cw >> 10) & 3;
        i64 adj = 0;
        if (i == 1) adj = rc == 2 ? 1 : 0;
        else if (i >= 2 && i <= 5) adj = (rc & 1) ? -1 : 0; // RC 01 = down, 11 = chop
        floatx80 r;
        r.high = hi[i];
        r.low = lo[i] + static_cast<u64>(adj);
        return xv(r);
    }

    u8 classify(value v) const {
        if (mode == 2) {
            const i32 kind = std::fpclassify(v.d);
            if (kind == FP_ZERO) return TAG_zero;
            if (kind == FP_NORMAL) return TAG_valid;
            return TAG_special;
        }
        const u32 e = v.x.high & 0x7FFF;
        if (e == 0) return v.x.low == 0 ? TAG_zero : TAG_special;
        if (e == 0x7FFF || !(v.x.low >> 63)) return TAG_special;
        return TAG_valid;
    }

    void stack_fault(bool overflow) {
        sw &= ~static_cast<u16>(SW_C1);
        if (overflow) sw |= SW_C1;
        raise(SW_IE | SW_SF);
    }

    [[nodiscard]] bool empty(u32 i) const { return tag[(top + i) & 7] == TAG_empty; }
    [[nodiscard]] floatx80 raw_physical(u32 p) const {
        if (mmx_raw_mask & (1u << p)) return packFloatx80(1, 0x7FFF, mmx[p]);
        return mode == 2 ? from_dbl(native_bank_get(p)) : st[p];
    }

    [[nodiscard]] floatx80 raw(u32 i) const { return raw_physical((top + i) & 7); }

    // FXSAVE stores register payloads in logical ST order while its abridged tag
    // bits name physical R0..R7.
    bool pack_host_x87(void *opaque, bool preserve_simd = false) const {
        if (mode == 2) return false;
        auto *image = static_cast<u8 *>(opaque);
        if (preserve_simd) {
            std::memset(image, 0, 24);
            std::memset(image + 32, 0, 128);
        } else std::memset(image, 0, 512);
        const auto put16 = [&](u32 offset, u16 value) { std::memcpy(image + offset, &value, 2); };
        const auto put32 = [&](u32 offset, u32 value) { std::memcpy(image + offset, &value, 4); };
        const auto put64 = [&](u32 offset, u64 value) { std::memcpy(image + offset, &value, 8); };
        put16(0, cw);
        put16(2, static_cast<u16>((sw & 0xc7ff) | ((top & 7) << 11)));
        u8 abridged = 0;
        for (u32 p = 0; p < 8; ++p)
            if (tag[p] != TAG_empty) abridged |= static_cast<u8>(1u << p);
        image[4] = abridged;
        put16(6, static_cast<u16>(opcode & 0x7ff));
        put64(8, ins_off);
        put64(16, data_off);
        if (!preserve_simd) {
            put32(24, 0x1f80); // valid masked MXCSR
            put32(28, 0xffbf);
        }
        for (u32 logical = 0; logical < 8; ++logical) {
            const u32 physical = (top + logical) & 7;
            const auto value = raw_physical(physical);
            put64(32 + logical * 16, value.low);
            put16(40 + logical * 16, value.high);
        }
        return true;
    }

    bool unpack_host_x87(const void *opaque) {
        if (mode == 2) return false;
        const auto *image = static_cast<const u8 *>(opaque);
        const auto get16 = [&](u32 offset) { u16 value; std::memcpy(&value, image + offset, 2); return value; };
        const auto get64 = [&](u32 offset) { u64 value; std::memcpy(&value, image + offset, 8); return value; };
        set_cw(get16(0));
        const u16 saved_sw = get16(2);
        sw = static_cast<u16>(saved_sw & 0xc7ff);
        top = static_cast<u8>((saved_sw >> 11) & 7);
        const u8 abridged = image[4];
        const u8 previous_mmx_raw_mask = mmx_raw_mask;
        mmx_raw_mask = 0;
        native_wide_mask = 0;
        for (u32 logical = 0; logical < 8; ++logical) {
            const u32 physical = (top + logical) & 7;
            floatx80 value{};
            value.low = get64(32 + logical * 16);
            value.high = get16(40 + logical * 16);
            st[physical] = value;
            // Negative x87 NaNs also have exponent/sign 0xffff.
            if ((previous_mmx_raw_mask & (1u << physical)) && value.high == 0xffff) {
                mmx[physical] = value.low;
                mmx_raw_mask |= static_cast<u8>(1u << physical);
            }
            tag[physical] = !(abridged & (1u << physical)) ? TAG_empty :
                (mmx_raw_mask & (1u << physical)) ? TAG_valid : classify(xv(value));
        }
        // FIP/FDP in a hardware image are host PCs.
        return true;
    }

    // Entering MMX makes every physical x87 register valid. An MMX destination write sets its
    // exponent.
    void begin_mmx() {
        u64 tag_image;
        std::memcpy(&tag_image, tag, sizeof(tag_image));
        if (mmx_raw_mask == 0xFF && native_wide_mask == 0 && top == 0 &&
            tag_image == 0) [[likely]]
            return;
        for (u32 p = 0; p < 8; p++) {
            if (!(mmx_raw_mask & (1u << p))) mmx[p] = raw_physical(p).low;
            tag[p] = TAG_valid;
        }
#if defined(EMUSYNE_X64_PARA)
        if (!host_simd_semantics(mode))
#endif
            mmx_raw_mask = 0xFF;
        native_wide_mask = 0;
        top = 0; // every MMX instruction aliases physical R0-R7 and forces x87 TOS to 000B
    }

    [[nodiscard]] u64 mmx_get(u32 p) {
        begin_mmx();
        return mmx[p & 7];
    }

    [[nodiscard]] u64 mmx_peek(u32 p) const {
        p &= 7;
        return (mmx_raw_mask & (1u << p)) ? mmx[p] : raw_physical(p).low;
    }

    void mmx_set(u32 p, u64 value) {
        begin_mmx();
        mmx[p & 7] = value;
#if defined(EMUSYNE_X64_PARA)
        if (host_simd_semantics(mode)) mmx_raw_mask |= static_cast<u8>(1u << (p & 7));
#endif
    }

    void emms() {
        // Intel SDM Vol. 3A Table 14-2: EMMS empties the tags and sets TOS to 000B.
        top = 0;
        for (u32 p = 0; p < 8; p++) tag[p] = TAG_empty;
        top = 0; // Intel MMX PRM 4.3.1: every MMX instruction resets TOS.
    }

    [[nodiscard]] value get(u32 i) const {
        const u32 p = (top + i) & 7;
        if (mmx_raw_mask & (1u << p)) return from_x80(raw_physical(p));
        return mode == 2 ? dv(native_bank_get(p)) : xv(st[p]);
    }

    void set(u32 i, value v, bool wide = false) {
        u32 p = (top + i) & 7;
        mmx_raw_mask &= static_cast<u8>(~(1u << p));
        if (mode == 2) native_bank_set(p, v.d, wide);
        else st[p] = v.x;
        tag[p] = classify(v);
    }

    void set_rounded_integer(u32 i, value v) {
        if (mode != 2 || native_precision != NATIVE_FP32) {
            set(i, v);
            return;
        }
        const u32 p = (top + i) & 7;
        mmx_raw_mask &= static_cast<u8>(~(1u << p));
        if (native_wide_mask & (1u << p)) ensure_host_control();
        st_f[p] = static_cast<f32>(v.d);
        native_wide_mask &= static_cast<u8>(~(1u << p));
        tag[p] = classify(v);
    }

    void set_raw(u32 i, value v, u8 t) { // FRSTOR trusts the incoming tag word, as the 387 does
        u32 p = (top + i) & 7;
        mmx_raw_mask &= static_cast<u8>(~(1u << p));
        if (mode == 2) native_bank_set(p, v.d);
        else st[p] = v.x;
        tag[p] = t;
    }

    void set_raw_x80(u32 i, floatx80 v, u8 t) {
        const u32 p = (top + i) & 7;
        // The data field remains architectural even with an empty tag, for example after EMMS.
        if (v.high == 0xFFFF) {
            mmx[p] = v.low;
            mmx_raw_mask |= static_cast<u8>(1u << p);
            native_wide_mask &= static_cast<u8>(~(1u << p));
            tag[p] = t;
            return;
        }
        set_raw(i, from_x80(v), t);
    }

    // A popped or freed register keeps its value: FSAVE/FXSAVE store it and MMX reads it.
    void retire_width(u32 p) {
        const u8 bit = static_cast<u8>(1u << p);
        if (!(native_wide_mask & bit)) [[likely]] return;
        native_wide_mask &= static_cast<u8>(~bit);
        if (native_precision == NATIVE_FP32) {
            ensure_host_control();
            st_f[p] = static_cast<f32>(st_d[p]);
        }
    }

    void release(u32 i) {
        const u32 p = (top + i) & 7;
        tag[p] = TAG_empty;
        retire_width(p);
    }

    void pop() {
        tag[top] = TAG_empty;
        retire_width(top);
        top = (top + 1) & 7;
    }

    void exchange_checked(u32 i) {
        bool e0 = empty(0), ei = empty(i);
        if (!e0 && !ei) {
            sw &= ~static_cast<u16>(SW_C1);
            exchange(i);
            return;
        }
        value a = get(0), b = get(i);
        if (e0 || ei) {
            stack_fault(false);
            if (!(cw & 1)) return; // unmasked: the handler sees the stack untouched
            if (e0) a = indefinite_value();
            if (ei) b = indefinite_value();
        }
        set(i, a);
        set(0, b);
    }

    void copy(u32 dst, u32 src) {
        const u32 dp = (top + dst) & 7;
        const u32 sp = (top + src) & 7;
        if (mmx_raw_mask & (1u << sp)) {
            mmx[dp] = mmx[sp];
            mmx_raw_mask |= static_cast<u8>(1u << dp);
        } else {
            mmx_raw_mask &= static_cast<u8>(~(1u << dp));
            if (mode == 2) native_bank_set(dp, native_bank_get(sp), native_bank_wide(sp));
            else st[dp] = st[sp];
        }
        tag[dp] = tag[sp];
    }

    void exchange(u32 i) {
        u8 tt = tag[top];
        u32 p = (top + i) & 7;
        if (mode == 2) {
            const f64 t = native_bank_get(top);
            const f64 q = native_bank_get(p);
            const bool tw = native_bank_wide(top);
            const bool qw = native_bank_wide(p);
            native_bank_set(top, q, qw);
            native_bank_set(p, t, tw);
        } else {
            const floatx80 t = st[top];
            st[top] = st[p];
            st[p] = t;
        }
        const u64 tm = mmx[top];
        mmx[top] = mmx[p];
        mmx[p] = tm;
        const bool tr = (mmx_raw_mask & (1u << top)) != 0;
        const bool pr = (mmx_raw_mask & (1u << p)) != 0;
        mmx_raw_mask &= static_cast<u8>(~((1u << top) | (1u << p)));
        if (tr) mmx_raw_mask |= static_cast<u8>(1u << p);
        if (pr) mmx_raw_mask |= static_cast<u8>(1u << top);
        tag[top] = tag[p];
        tag[p] = tt;
    }

    // reading an empty register is a stack underflow: masked, the operand becomes the indefinite QNaN
    bool read(u32 i, value &out) {
        if (empty(i)) {
            stack_fault(false);
            out = indefinite_value();
            return false;
        }
        out = get(i);
        return true;
    }

    // The load instructions, FLD, FILD, FBLD, the FLD constants: C1 = 0, unless the push
    // overflows the stack, which sets it. Instructions that push a computed result, FPTAN,
    // FXTRACT, FSINCOS, keep their own C1.
    bool load_push(value v, bool wide = false) {
        sw &= ~static_cast<u16>(SW_C1);
        return push(v, wide);
    }

    // FCHS, FABS, FST/FSTP ST(i), FINCSTP and FDECSTP set C1 = 0 (SDM), as an empty ST(0)'s stack
    // fault does too.
    void clear_c1() { sw &= ~static_cast<u16>(SW_C1); }

    bool push(value v, bool wide = false) {
        u32 p = (top - 1) & 7;
        if (tag[p] != TAG_empty) {
            stack_fault(true);
            if (cw & 1) {
                top = static_cast<u8>(p);
                mmx_raw_mask &= static_cast<u8>(~(1u << p));
                if (mode == 2) native_bank_set(p, std::numeric_limits<f64>::quiet_NaN());
                else st[p] = indefinite();
                tag[p] = TAG_special;
            }
            return false;
        }
        top = static_cast<u8>(p);
        mmx_raw_mask &= static_cast<u8>(~(1u << p));
        if (mode == 2) native_bank_set(p, v.d, wide);
        else st[p] = v.x;
        tag[p] = classify(v);
        return true;
    }

    void set_cc(bool c3, bool c2, bool c0) {
        sw &= ~static_cast<u16>(SW_C0 | SW_C2 | SW_C3);
        if (c3) sw |= SW_C3;
        if (c2) sw |= SW_C2;
        if (c0) sw |= SW_C0;
    }

    void compare(value a, value b, bool quiet) {
        if (mode == 2) [[likely]] {
            sw &= ~static_cast<u16>(SW_C1);
            const f64 av = a.d, bv = b.d;
            if (std::isnan(av) || std::isnan(bv)) {
                if (!quiet || native_is_signaling_nan(av) || native_is_signaling_nan(bv))
                    raise(SW_IE);
                set_cc(true, true, true);
                return;
            }
            if (av == bv) set_cc(true, false, false);
            else if (av < bv) set_cc(false, false, true);
            else set_cc(false, false, false);
            return;
        }
        u64 a_bits, b_bits;
        if (host_fpu_enabled && exact_to_f64(a.x, a_bits) && exact_to_f64(b.x, b_bits)) {
#if defined(PC_CI_RUNTIME_PROFILES)
            profile_increment<&profile_state::host_compare_hits>();
#endif
            sw &= ~static_cast<u16>(SW_C1);
            const f64 av = native_f64(a_bits);
            const f64 bv = native_f64(b_bits);
            if (av == bv) set_cc(true, false, false);
            else if (av < bv) set_cc(false, false, true);
            else set_cc(false, false, false);
            return;
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (host_fpu_enabled) profile_increment<&profile_state::host_compare_fallbacks>();
#endif
        apply_control();
        sw &= ~static_cast<u16>(SW_C1);
        if (floatx80_is_nan(a.x) || floatx80_is_nan(b.x)) {
            if (!quiet || floatx80_is_signaling_nan(a.x) || floatx80_is_signaling_nan(b.x)) raise(SW_IE);
            set_cc(true, true, true);
            return;
        }
        if (floatx80_eq(a.x, b.x)) set_cc(true, false, false);
        else if (floatx80_lt(a.x, b.x)) set_cc(false, false, true);
        else set_cc(false, false, false);
        fold();
    }

    void fxam() {
        const value v = get(0);
        sw &= ~static_cast<u16>(SW_C1);
        if (mode == 2 ? std::signbit(v.d) : (v.x.high & 0x8000)) sw |= SW_C1;
        if (empty(0)) {
            set_cc(true, false, true);
            return;
        }
        if (mode == 2) {
            switch (std::fpclassify(v.d)) {
                case FP_NAN: set_cc(false, false, true); break;
                case FP_INFINITE: set_cc(false, true, true); break;
                case FP_ZERO: set_cc(true, false, false); break;
                case FP_SUBNORMAL: set_cc(true, true, false); break;
                default: set_cc(false, true, false); break;
            }
        } else {
            const u32 e = v.x.high & 0x7FFF;
            if (e == 0x7FFF) set_cc(false, (v.x.low << 1) == 0, true);
            else if (e == 0) set_cc(true, v.x.low != 0, false);
            else if (!(v.x.low >> 63)) set_cc(false, false, false);
            else set_cc(false, true, false);
        }
    }

    value arith(u32 op, value a, value b, bool wide = false) {
        floatx80 r;
        if (mode == 2) [[likely]] {
            // Only arithmetic with an explicit m64 operand computes and stays in double, since
            // the legacy magic-bias conversion, FADD m64 2^52+2^51 then FSTP m64, encodes its
            // integer in those low bits.
            ensure_host_control();
            const f64 av = a.d, bv = b.d;
            f64 rv;
            wide = native_precision == NATIVE_FP32 && wide;
            if (effective_native_precision() == 0 && !wide) {
                const f32 fa = static_cast<f32>(av), fb = static_cast<f32>(bv);
                f32 fr;
                switch (op) {
                    case OP_add: fr = fa + fb; break;
                    case OP_mul: fr = fa * fb; break;
                    case OP_sub: fr = fa - fb; break;
                    case OP_subr: fr = fb - fa; break;
                    case OP_div: fr = fa / fb; break;
                    default: fr = fb / fa; break;
                }
                rv = fr;
            } else {
                switch (op) {
                    case OP_add: rv = av + bv; break;
                    case OP_mul: rv = av * bv; break;
                    case OP_sub: rv = av - bv; break;
                    case OP_subr: rv = bv - av; break;
                    case OP_div: rv = av / bv; break;
                    default: rv = bv / av; break;
                }
            }
            sw &= ~static_cast<u16>(SW_C1);
            if (std::isnan(rv)) {
                if (!std::isnan(av) && !std::isnan(bv)) raise(SW_IE); // 0/0, inf-inf, 0*inf, ...
            } else if (op == OP_div || op == OP_divr) {
                if ((op == OP_div ? bv : av) == 0.0) raise(SW_ZE);
            }
            return dv(rv);
        }
        if (host_arith(op, a.x, b.x, r)) {
#if defined(PC_CI_RUNTIME_PROFILES)
            profile_increment<&profile_state::host_arith_hits>();
#endif
            sw &= ~static_cast<u16>(SW_C1);
            apply_control();
            switch (op) {
                case OP_add: (void)floatx80_add(a.x, b.x); break;
                case OP_mul: (void)floatx80_mul(a.x, b.x); break;
                case OP_sub: (void)floatx80_sub(a.x, b.x); break;
                case OP_subr: (void)floatx80_sub(b.x, a.x); break;
                case OP_div: (void)floatx80_div(a.x, b.x); break;
                default: (void)floatx80_div(b.x, a.x); break;
            }
            fold();
            note_denormal(a.x);
            note_denormal(b.x);
            return xv(r);
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (host_fpu_enabled) profile_increment<&profile_state::host_arith_fallbacks>();
#endif
        apply_control();
        switch (op) {
            case OP_add: r = floatx80_add(a.x, b.x); break;
            case OP_mul: r = floatx80_mul(a.x, b.x); break;
            case OP_sub: r = floatx80_sub(a.x, b.x); break;
            case OP_subr: r = floatx80_sub(b.x, a.x); break;
            case OP_div: r = floatx80_div(a.x, b.x); break;
            default: r = floatx80_div(b.x, a.x); break;
        }
        sw &= ~static_cast<u16>(SW_C1);
        fold();
        note_denormal(a.x);
        note_denormal(b.x);
        return xv(fix_nan(r, a.x, b.x));
    }

    value from_f32_note(u32 v) { // exponent 0 with a nonzero fraction is a denormal source
        if ((v & 0x7F800000u) == 0 && (v & 0x7FFFFFu) != 0) raise(SW_DE);
        return from_f32(v);
    }

    value from_f64_note(u64 v) {
        if ((v & 0x7FF0000000000000ULL) == 0 && (v & 0xFFFFFFFFFFFFFULL) != 0) raise(SW_DE);
        return from_f64(v);
    }

    value from_f32(u32 v) {
        if (mode == 2) return dv(static_cast<f64>(native_f32(v)));
        const u32 exponent = (v >> 23) & 0xFF;
        if (exponent && exponent != 0xFF)
            return xv(exact_from_f32(v));
        if (!(v & 0x7FFFFFFF))
            return xv(zero((v >> 31) != 0));
        apply_control();
        floatx80 r = float32_to_floatx80(v);
        fold();
        return xv(r);
    }

    value from_f64(u64 v) {
        if (mode == 2) return dv(native_f64(v));
        const u32 exponent = static_cast<u32>((v >> 52) & 0x7FF);
        if (exponent && exponent != 0x7FF)
            return xv(exact_from_f64(v));
        if (!(v & 0x7FFFFFFFFFFFFFFFULL))
            return xv(zero((v >> 63) != 0));
        apply_control();
        floatx80 r = float64_to_floatx80(v);
        fold();
        return xv(r);
    }

    value from_i32(i32 v) const { return mode == 2 ? dv(static_cast<f64>(v)) : xv(exact_from_i64(v)); }
    value from_i64(i64 v) {
        if (mode != 2) return xv(exact_from_i64(v));
        ensure_host_control();
        return dv(static_cast<f64>(v));
    }

    u32 to_f32(value v) {
        if (mode == 2) {
            ensure_host_control();
            const f64 d = v.d;
            const f32 f = static_cast<f32>(d);
            sw &= ~static_cast<u16>(SW_C1);
            if (!std::isnan(d)) {
                const bool inexact = static_cast<f64>(f) != d;
                if (std::isinf(f) && !std::isinf(d)) raise(SW_OE | SW_PE);
                else if (inexact && (f == 0.0f || std::fpclassify(f) == FP_SUBNORMAL))
                    raise(SW_UE | SW_PE);
                else if (inexact) raise(SW_PE);
            }
            return native_bits(f);
        }
        u32 exact;
        if (exact_to_f32(v.x, exact)) {
            sw &= ~static_cast<u16>(SW_C1);
            return exact;
        }
        apply_control();
        float32 r = floatx80_to_float32(v.x);
        sw &= ~static_cast<u16>(SW_C1);
        fold();
        return r;
    }

    u64 to_f64(value v) {
        if (mode == 2) {
            sw &= ~static_cast<u16>(SW_C1);
            return native_bits(v.d);
        }
        u64 exact;
        if (exact_to_f64(v.x, exact)) {
            sw &= ~static_cast<u16>(SW_C1);
            return exact;
        }
        apply_control();
        float64 r = floatx80_to_float64(v.x);
        sw &= ~static_cast<u16>(SW_C1);
        fold();
        return r;
    }

    f64 round_integer(f64 d, bool trunc) const {
        if (trunc) return std::trunc(d); // FISTTP ignores RC
        if (!std::isfinite(d)) return d;
        switch ((cw >> 10) & 3) {
        case 1: return std::floor(d);
        case 2: return std::ceil(d);
        case 3: return std::trunc(d);
        default: {
            const f64 lo = std::floor(d);
            const f64 fraction = d - lo;
            // A binary64 half-way fraction is representable only below 2^52.
            const f64 r = fraction < 0.5 ? lo : fraction > 0.5 ? lo + 1.0
                           : (static_cast<i64>(lo) & 1)                   ? lo + 1.0 : lo;
            // Rounding keeps the sign: -0.3 rounds to -0.
            return std::copysign(r, d);
        }
        }
    }

    // integer stores substitute the "integer indefinite" (most negative value) on a masked IE
    i32 to_int(value v, bool trunc, u32 bits) {
        if (mode == 2) {
            const f64 d = v.d;
            sw &= ~static_cast<u16>(SW_C1);
            const f64 limit_lo = bits == 16 ? -32768.0 : -2147483648.0;
            const f64 limit_hi = bits == 16 ? 32767.0 : 2147483647.0;
            if (std::isnan(d) || d < limit_lo - 1.0 || d > limit_hi + 1.0) {
                raise(SW_IE);
                return bits == 16 ? static_cast<i32>(static_cast<i16>(0x8000))
                                  : static_cast<i32>(0x80000000u);
            }
            const f64 rd = round_integer(d, trunc);
            if (rd < limit_lo || rd > limit_hi) {
                raise(SW_IE);
                return bits == 16 ? static_cast<i32>(static_cast<i16>(0x8000))
                                  : static_cast<i32>(0x80000000u);
            }
            if (rd != d) {
                raise(SW_PE);
                if (rd > d) sw |= SW_C1; // rounded up
            }
            return static_cast<i32>(rd);
        }
        apply_control();
        int32 r = trunc ? floatx80_to_int32_round_to_zero(v.x) : floatx80_to_int32(v.x);
        sw &= ~static_cast<u16>(SW_C1);
        bool bad = (float_exception_flags & float_flag_invalid) != 0;
        if (bits == 16 && (r > 32767 || r < -32768)) bad = true;
        if (bad) {
            raise(SW_IE);
            return bits == 16 ? static_cast<i32>(static_cast<i16>(0x8000)) : static_cast<i32>(0x80000000u);
        }
        fold();
        return r;
    }

    i64 to_int64(value v, bool trunc) {
        if (mode == 2) {
            const f64 d = v.d;
            sw &= ~static_cast<u16>(SW_C1);
            if (std::isnan(d) || d < -9.2233720368547758e18 || d >= 9.2233720368547758e18) {
                raise(SW_IE);
                return static_cast<i64>(0x8000000000000000ULL);
            }
            const f64 rd = round_integer(d, trunc);
            if (rd != d) {
                raise(SW_PE);
                if (rd > d) sw |= SW_C1;
            }
            return static_cast<i64>(rd);
        }
        apply_control();
        int64 r = trunc ? floatx80_to_int64_round_to_zero(v.x) : floatx80_to_int64(v.x);
        sw &= ~static_cast<u16>(SW_C1);
        if (float_exception_flags & float_flag_invalid) {
            raise(SW_IE);
            return static_cast<i64>(0x8000000000000000ULL);
        }
        fold();
        return r;
    }

    value sqrt(value v) {
        if (mode == 2) {
            ensure_host_control();
            const f64 d = v.d;
            sw &= ~static_cast<u16>(SW_C1);
            if (d < 0.0) {
                raise(SW_IE);
                return indefinite_value();
            }
            if (effective_native_precision() == 0)
                return dv(static_cast<f64>(std::sqrt(static_cast<f32>(d))));
            return dv(std::sqrt(d));
        }
        apply_control();
        floatx80 r = floatx80_sqrt(v.x);
        sw &= ~static_cast<u16>(SW_C1);
        fold();
        return xv(fix_nan(r, v.x, v.x));
    }

    value round_int(value v) {
        if (mode == 2) {
            sw &= ~static_cast<u16>(SW_C1);
            const f64 r = round_integer(v.d, false);
            if (r != v.d) {
                raise(SW_PE);
                if (r > v.d) sw |= SW_C1;
            }
            return dv(r);
        }
        apply_control();
        floatx80 r = floatx80_round_to_int(v.x);
        sw &= ~static_cast<u16>(SW_C1);
        fold();
        return xv(r);
    }

    static floatx80 scale2(floatx80 v, i32 n) {
        floatx80 r = v;
        r.high = static_cast<bits16>(r.high + n);
        return r;
    }

    // FSCALE: ST(0) * 2^trunc(ST(1)).
    value scale(value a, value b) {
        if (mode == 2) {
            ensure_host_control();
            sw &= ~static_cast<u16>(SW_C1);
            f64 n = std::trunc(b.d);
            if (std::isnan(n)) n = 32767.0;
            n = std::clamp(n, -32767.0, 32767.0);
            const f64 r = std::scalbn(a.d, static_cast<i32>(n));
            if (std::isinf(r) && std::isfinite(a.d)) raise(SW_OE | SW_PE);
            else if ((r == 0.0 || std::fpclassify(r) == FP_SUBNORMAL) && a.d != 0.0)
                raise(SW_UE | SW_PE);
            return dv(r);
        }
        if (is_nan(a.x) || is_nan(b.x)) { // a NaN scale factor is the result too, not a count
            sw &= ~static_cast<u16>(SW_C1);
            if (floatx80_is_signaling_nan(a.x) || floatx80_is_signaling_nan(b.x)) raise(SW_IE);
            return xv(pick_nan(a.x, b.x));
        }
        apply_control();
        int32 n = floatx80_to_int32_round_to_zero(b.x);
        if (float_exception_flags & float_flag_invalid) n = (b.x.high & 0x8000) ? -32767 : 32767;
        float_exception_flags = 0;
        floatx80 r = a.x;
        while (n != 0) {
            i32 step = n > 16383 ? 16383 : (n < -16383 ? -16383 : n);
            r = floatx80_mul(r, packFloatx80(0, 16383 + step, 0x8000000000000000ULL));
            n -= step;
            if ((r.high & 0x7FFF) == 0x7FFF || ((r.high & 0x7FFF) == 0 && r.low == 0)) break;
        }
        sw &= ~static_cast<u16>(SW_C1);
        fold();
        return xv(r);
    }

    // FPREM/FPREM1: C2 flags an incomplete, partial reduction.
    value prem(value a, value b, bool ieee) {
        if (mode == 2) {
            ensure_host_control();
            sw &= ~static_cast<u16>(SW_C0 | SW_C1 | SW_C2 | SW_C3);
            if (std::isnan(a.d) || std::isnan(b.d) || std::isinf(a.d) || b.d == 0.0) {
                raise(SW_IE);
                return dv(std::numeric_limits<f64>::quiet_NaN());
            }
            if (std::isinf(b.d)) return a;
            if (a.d == 0.0) return a;
            const i32 diff = std::ilogb(std::fabs(a.d)) - std::ilogb(std::fabs(b.d));
            if (diff >= 64) {
                // Pentium performs a partial reduction and sets C2.
                const i32 shift = diff - 32;
                const f64 divisor = std::scalbn(std::fabs(b.d), shift);
                const f64 q = std::trunc(std::fabs(a.d) / divisor);
                const f64 magnitude = std::fabs(a.d) - q * divisor;
                sw |= SW_C2;
                return dv(std::copysign(magnitude, a.d));
            }
            i32 q = 0;
            f64 r;
            if (ieee) {
                r = std::remquo(a.d, b.d, &q);
            } else {
                r = std::fmod(a.d, b.d);
                const f64 quotient = std::trunc(a.d / b.d);
                q = static_cast<i32>(std::fmod(std::fabs(quotient), 8.0));
            }
            if (q & 4) sw |= SW_C0;
            if (q & 2) sw |= SW_C3;
            if (q & 1) sw |= SW_C1;
            if (std::isnan(r) && !std::isnan(a.d) && !std::isnan(b.d)) raise(SW_IE);
            return dv(r);
        }
        u32 ea = a.x.high & 0x7FFF, eb = b.x.high & 0x7FFF;
        sw &= ~static_cast<u16>(SW_C0 | SW_C1 | SW_C2 | SW_C3);
        if (ea == 0x7FFF || eb == 0x7FFF || ea == 0 || eb == 0) {
            apply_control();
            floatx80 r = floatx80_rem(a.x, b.x);
            fold();
            return xv(fix_nan(r, a.x, b.x));
        }
        float_rounding_mode = float_round_nearest_even;
        floatx80_rounding_precision = 80;
        float_exception_flags = 0;

        bool sign = (a.x.high & 0x8000) != 0;
        floatx80 r = a.x;
        r.high &= 0x7FFF;
        floatx80 bb = b.x;
        bb.high &= 0x7FFF;
        i32 diff = static_cast<i32>(ea) - static_cast<i32>(eb);
        i32 stop = diff >= 64 ? diff - 32 : 0;
        u64 q = 0;
        while ((r.high & 0x7FFF) != 0 || r.low != 0) {
            i32 sh = static_cast<i32>(r.high & 0x7FFF) - static_cast<i32>(eb);
            if (sh < stop || sh < 0) break;
            floatx80 s = scale2(bb, sh);
            if (floatx80_lt(r, s)) {
                if (sh == 0) break;
                sh--;
                s = scale2(bb, sh);
            }
            r = floatx80_sub(r, s);
            q += 1ULL << (sh < 63 ? sh : 63);
        }
        if (floatx80_lt(r, bb)) {
            if (ieee) { // round the quotient to nearest-even instead of truncating it
                floatx80 twice = scale2(r, 1);
                if (floatx80_lt(bb, twice) || (floatx80_eq(bb, twice) && (q & 1))) {
                    r = floatx80_sub(r, bb);
                    q++;
                }
            }
            if (q & 4) sw |= SW_C0;
            if (q & 2) sw |= SW_C3;
            if (q & 1) sw |= SW_C1;
        } else {
            sw |= SW_C2;
        }
        if (sign) r.high ^= 0x8000;
        fold();
        return xv(r);
    }

    // The 387's transcendental results are not bit-exactly specified; Intel documents only
    // an error bound.
    static long double to_ld(floatx80 v) {
        bool sign = (v.high & 0x8000) != 0;
        u32 e = v.high & 0x7FFF;
        if (e == 0x7FFF) {
            if ((v.low << 1) != 0) return std::nanl("");
            return sign ? -HUGE_VALL : HUGE_VALL;
        }
        long double m = std::ldexp(static_cast<long double>(v.low), -63);
        long double r = std::ldexp(m, static_cast<i32>(e) - 16383);
        return sign ? -r : r;
    }

    static floatx80 from_ld(long double d) {
        if (std::isnan(d)) return indefinite();
        bool sign = std::signbit(d);
        if (std::isinf(d)) return infinity(sign);
        if (d == 0.0L) return zero(sign);
        i32 e = 0;
        long double m = std::frexp(std::fabs(d), &e); // 0.5 <= m < 1
        u64 sig = static_cast<u64>(std::ldexp(m, 64));
        i32 exp = e - 1 + 16383;
        if (exp >= 0x7FFF) return infinity(sign);
        if (exp <= 0) return zero(sign);
        return packFloatx80(sign, exp, sig);
    }

    // FSIN/FCOS/FSINCOS/FPTAN leave the operand alone and flag C2 when it is too large to reduce.
    [[nodiscard]] bool out_of_range(value v) const {
        return mode == 2 ? std::fabs(v.d) >= 0x1p63
                         : (v.x.high & 0x7FFF) >= 16383 + 63;
    }

    // A NaN operand is the result, quieted, with IE only for an SNaN; the result is exact,
    // so no PE.
    [[nodiscard]] bool nan_operands(floatx80 a, floatx80 b, floatx80 &r) {
        if (!is_nan(a) && !is_nan(b)) return false;
        if (floatx80_is_signaling_nan(a) || floatx80_is_signaling_nan(b)) raise(SW_IE);
        r = pick_nan(a, b);
        return true;
    }

    // FSIN/FCOS/FSINCOS/FPTAN: a NaN is its own result; an infinity is an invalid operation,
    // giving the indefinite, SDM vol. 1, table 8-10. C2 is clear.
    [[nodiscard]] bool trig_special(floatx80 v, floatx80 &r) {
        if ((v.high & 0x7FFF) != 0x7FFF) return false;
        sw &= ~static_cast<u16>(SW_C1 | SW_C2);
        if (!nan_operands(v, v, r)) {
            raise(SW_IE);
            r = indefinite();
        }
        return true;
    }

    void f2xm1() {
        value a;
        if (!read(0, a)) { set(0, indefinite_value()); return; }
        sw &= ~static_cast<u16>(SW_C1);
        if (mode == 2) {
            ensure_host_control();
            set(0, dv(std::exp2(a.d) - 1.0));
            raise(SW_PE);
            return;
        }
        floatx80 nan;
        if (nan_operands(a.x, a.x, nan)) { set(0, xv(nan)); return; }
        const long double x = to_ld(a.x);
        apply_host_control();
        const long double result = std::exp2(x);
        apply_host_control();
        set(0, xv(from_ld(result - 1.0L)));
        raise(SW_PE);
        apply_host_control();
    }

    void fyl2x(bool plus1) {
        value a, b;
        if (!read(0, a) || !read(1, b)) {
            pop();
            set(0, indefinite_value());
            return;
        }
        sw &= ~static_cast<u16>(SW_C1);
        if (mode == 2) {
            ensure_host_control();
            const f64 x = a.d + (plus1 ? 1.0 : 0.0);
            if (x < 0.0) {
                pop();
                raise(SW_IE);
                set(0, indefinite_value());
                return;
            }
            const f64 r = b.d * std::log2(x);
            pop();
            set(0, dv(r));
            raise(SW_PE);
            return;
        }
        floatx80 nan;
        if (nan_operands(a.x, b.x, nan)) {
            pop();
            set(0, xv(nan));
            return;
        }
        long double x = to_ld(a.x);
        apply_host_control();
        if (plus1) x += 1.0L;
        if (x < 0.0L) {
            pop();
            raise(SW_IE);
            set(0, indefinite_value());
            return;
        }
        const long double b_value = to_ld(b.x);
        apply_host_control();
        const long double logarithm = std::log2(x);
        apply_host_control();
        const long double r = b_value * logarithm;
        pop();
        if (std::isnan(r)) { // 0*log2(+inf), 0*log2(0), inf*log2(1): invalid operations
            raise(SW_IE);
            set(0, xv(indefinite()));
        } else {
            set(0, xv(from_ld(r)));
            raise(SW_PE);
        }
        apply_host_control();
    }

    void fptan() {
        value a;
        if (!read(0, a)) { set(0, indefinite_value()); return; }
        floatx80 special;
        if (mode != 2 && trig_special(a.x, special)) { // the tangent; 1.0 is still pushed
            set(0, xv(special));
            push(constant(0));
            return;
        }
        if (out_of_range(a)) { sw |= SW_C2; return; }
        sw &= ~static_cast<u16>(SW_C1 | SW_C2);
        if (mode == 2) {
            ensure_host_control();
            set(0, dv(std::tan(a.d)));
            push(dv(1.0));
            raise(SW_PE);
            return;
        }
        const long double x = to_ld(a.x);
        apply_host_control();
        const long double result = std::tan(x);
        apply_host_control();
        set(0, xv(from_ld(result)));
        push(constant(0));
        raise(SW_PE);
        apply_host_control();
    }

    void fpatan() {
        value a, b;
        if (!read(0, a) || !read(1, b)) {
            pop();
            set(0, indefinite_value());
            return;
        }
        sw &= ~static_cast<u16>(SW_C1);
        if (mode == 2) {
            ensure_host_control();
            const f64 r = std::atan2(b.d, a.d);
            pop();
            set(0, dv(r));
            raise(SW_PE);
            return;
        }
        floatx80 nan;
        if (nan_operands(a.x, b.x, nan)) {
            pop();
            set(0, xv(nan));
            return;
        }
        const long double y = to_ld(b.x);
        apply_host_control();
        const long double x = to_ld(a.x);
        apply_host_control();
        const long double r = std::atan2(y, x);
        apply_host_control();
        pop();
        set(0, xv(from_ld(r)));
        raise(SW_PE);
        apply_host_control();
    }

    void fsin() {
        value a;
        if (!read(0, a)) { set(0, indefinite_value()); return; }
        floatx80 special;
        if (mode != 2 && trig_special(a.x, special)) { set(0, xv(special)); return; }
        if (out_of_range(a)) { sw |= SW_C2; return; }
        sw &= ~static_cast<u16>(SW_C1 | SW_C2);
        if (mode == 2) {
            ensure_host_control();
            set(0, dv(std::sin(a.d)));
            raise(SW_PE);
            return;
        }
        const long double x = to_ld(a.x);
        apply_host_control();
        const long double result = std::sin(x);
        apply_host_control();
        set(0, xv(from_ld(result)));
        raise(SW_PE);
        apply_host_control();
    }

    void fcos() {
        value a;
        if (!read(0, a)) { set(0, indefinite_value()); return; }
        floatx80 special;
        if (mode != 2 && trig_special(a.x, special)) { set(0, xv(special)); return; }
        if (out_of_range(a)) { sw |= SW_C2; return; }
        sw &= ~static_cast<u16>(SW_C1 | SW_C2);
        if (mode == 2) {
            ensure_host_control();
            set(0, dv(std::cos(a.d)));
            raise(SW_PE);
            return;
        }
        const long double x = to_ld(a.x);
        apply_host_control();
        const long double result = std::cos(x);
        apply_host_control();
        set(0, xv(from_ld(result)));
        raise(SW_PE);
        apply_host_control();
    }

    void fsincos() {
        value a;
        if (!read(0, a)) { set(0, indefinite_value()); return; }
        floatx80 special;
        if (mode != 2 && trig_special(a.x, special)) { // the sine and the cosine alike
            set(0, xv(special));
            push(xv(special));
            return;
        }
        if (out_of_range(a)) { sw |= SW_C2; return; }
        sw &= ~static_cast<u16>(SW_C1 | SW_C2);
        if (mode == 2) {
            ensure_host_control();
            const f64 sine = std::sin(a.d);
            const f64 cosine = std::cos(a.d);
            set(0, dv(sine));
            push(dv(cosine));
            raise(SW_PE);
            return;
        }
        const long double x = to_ld(a.x);
        apply_host_control();
        const long double sine = std::sin(x);
        apply_host_control();
        const long double cosine = std::cos(x);
        apply_host_control();
        set(0, xv(from_ld(sine)));
        push(xv(from_ld(cosine)));
        raise(SW_PE);
        apply_host_control();
    }

    void fxtract() {
        value a;
        if (!read(0, a)) { set(0, indefinite_value()); return; }
        sw &= ~static_cast<u16>(SW_C1);
        if (mode == 2) {
            ensure_host_control();
            if (a.d == 0.0) {
                raise(SW_ZE);
                set(0, infinity_value(true));
                push(a);
                return;
            }
            const i32 exponent = std::ilogb(std::fabs(a.d));
            const f64 sig = std::scalbn(a.d, -exponent);
            set(0, dv(static_cast<f64>(exponent)));
            push(dv(sig));
            return;
        }
        floatx80 nan;
        if (nan_operands(a.x, a.x, nan)) { // the exponent and the significand of a NaN alike
            set(0, xv(nan));
            push(xv(nan));
            return;
        }
        u32 e = a.x.high & 0x7FFF;
        if (e == 0 && a.x.low == 0) {
            raise(SW_ZE);
            set(0, infinity_value(true));
            push(a);
            return;
        }
        floatx80 sig = a.x;
        sig.high = static_cast<bits16>((a.x.high & 0x8000) | 0x3FFF);
        set(0, from_i32(static_cast<i32>(e) - 16383));
        push(xv(sig));
    }
};

static_assert(offsetof(core, mmx_raw_mask) == offsetof(core, native_wide_mask) + 1);
static_assert(offsetof(core, ins_sel) == offsetof(core, ins_off) + 4);
static_assert(offsetof(core, opcode) == offsetof(core, ins_off) + 6);
static_assert(offsetof(core, data_off) == offsetof(core, ins_off) + 8);
static_assert(offsetof(core, data_sel) == offsetof(core, data_off) + 4);
static_assert(offsetof(core, data_reserved) == offsetof(core, data_off) + 6);
static_assert(offsetof(core, data_reserved) + sizeof(u16) == offsetof(core, ins_off) + 16);

} // namespace X87
