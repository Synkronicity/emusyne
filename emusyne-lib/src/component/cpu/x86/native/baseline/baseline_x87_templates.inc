                // skip: bytes of the inline section left out from its start.
                const auto define_fragment = [&](native_ci::instruction_template &out,
                                                 const a64_fragment &fragment, size_t skip = 0) {
                    const size_t split = fragment.split / sizeof(u32);
                    std::vector<u32> words(fragment.words.begin() + skip / sizeof(u32),
                                           fragment.words.begin() + split);
                    std::vector<native_ci::patch> patches;
                    outlined_code cold;
                    cold.words.assign(fragment.words.begin() + split, fragment.words.end());
                    for (auto patch : fragment.patches) {
                        if (patch.offset < skip) continue;
                        if (patch.offset < fragment.split) {
                            patch.offset -= skip;
                            patches.push_back(patch);
                        } else {
                            patch.offset -= fragment.split;
                            cold.patches.push_back(patch);
                        }
                    }
                    const auto at = [&](size_t offset, bool outlined) {
                        return (outlined ? offset - fragment.split : offset - skip) / sizeof(u32);
                    };
                    for (const auto &link : fragment.links) {
                        if (link.source < skip) continue;
                        const bool from_cold = link.source >= fragment.split;
                        cold.links.push_back({at(link.source, from_cold), from_cold,
                                              at(link.target, link.target_cold),
                                              link.target_cold});
                    }
                    const size_t tail = words.size() * sizeof(u32);
                    words.push_back(0xd61f0000u | (ret << 5));
                    patches.push_back({.kind = native_ci::patch_kind::terminal,
                                       .offset = tail, .reg = ret});
                    std::vector<native_ci::recovery_site> recovery(fragment.recovery.begin(),
                                                                   fragment.recovery.end());
                    for (auto &site : recovery) {
                        site.offset -= skip;
                        site.first_visible_mutation -= skip;
                    }
                    return define_outlined(out, words, patches, recovery, cold);
                };
                // Every x87 form opens with its CR0.TS/EM test (x87.a64's x87_guard), a TBNZ on the
                // mask register's NSM_FPU_OK bit. Its warm form, for a cell after one that made the
                // test in the same basic block, starts after that instruction.
                const auto define_x87 = [&](native_ci::instruction_template &out,
                                            native_ci::instruction_template &warm,
                                            const a64_fragment &fragment) {
                    const auto at_start = [](const auto &item) { return item.offset == 0; };
                    const bool opens_with_test = fragment.split >= sizeof(u32) &&
                        (fragment.words[0] & 0xfff8001fu) == 0x37e00016u && // tbnz x22, #28, Lexact
                        std::ranges::count_if(fragment.patches, at_start) == 1 &&
                        std::ranges::find_if(fragment.patches, at_start)->parameter_id ==
                            P_MASK_REG &&
                        std::ranges::none_of(fragment.recovery, at_start) &&
                        std::ranges::none_of(fragment.links, [](const a64_cross_link &link) {
                            return !link.target_cold && link.target == 0;
                        });
                    if (!opens_with_test) {
                        error = "x87 form does not open with its CR0.TS/EM test";
                        return false;
                    }
                    return define_fragment(out, fragment) &&
                           define_fragment(warm, fragment, sizeof(u32));
                };
                constexpr u32 widths[5]{2, 4, 8, 10, 16};
                for (u32 direct = 0; direct < 2; ++direct)
                for (u32 write = 0; write < 2; ++write)
                for (u32 address16 = 0; address16 < 2; ++address16)
                for (u32 has_base = 0; has_base < 2; ++has_base)
                for (u32 has_index = 0; has_index < 2; ++has_index)
                for (u32 scale = 0; scale < 4; ++scale)
                for (u32 width = 0; width < 5; ++width) {
                    if (direct && write) continue;
                    std::vector<u32> words;
                    std::vector<native_ci::patch> patches;
                    append_scalar_address(words, patches, direct, write, address16, has_base,
                                          has_index, scale, 31, widths[width]);
                    const size_t tail = words.size() * sizeof(u32);
                    words.push_back(0xd61f0000u | (ret << 5));
                    patches.push_back({.kind = native_ci::patch_kind::terminal,
                                       .offset = tail, .reg = ret});
                    if (!define_memory(x87_address[direct][write][address16][has_base]
                                                  [has_index][scale][width],
                                       words, patches, no_recovery)) return;
                }
                const a64_fragment *const bodies[X87_ARITH32][3][4] = {
                    {{&x87_fld32_f32_pm, &x87_fld32_f32_pmseg, &x87_fld32_f32_lin,
                      &x87_fld32_f32_none},
                     {&x87_fld32_f64_pm, &x87_fld32_f64_pmseg, &x87_fld32_f64_lin,
                      &x87_fld32_f64_none},
                     {&x87_fld32_mix_pm, &x87_fld32_mix_pmseg, &x87_fld32_mix_lin,
                      &x87_fld32_mix_none}},
                    {{&x87_fld64_f32_pm, &x87_fld64_f32_pmseg, &x87_fld64_f32_lin,
                      &x87_fld64_f32_none},
                     {&x87_fld64_f64_pm, &x87_fld64_f64_pmseg, &x87_fld64_f64_lin,
                      &x87_fld64_f64_none},
                     {&x87_fld64_mix_pm, &x87_fld64_mix_pmseg, &x87_fld64_mix_lin,
                      &x87_fld64_mix_none}},
                    {{&x87_fst32_f32_pm_keep, &x87_fst32_f32_pmseg_keep,
                      &x87_fst32_f32_lin_keep, &x87_fst32_f32_none_keep},
                     {&x87_fst32_f64_pm_keep, &x87_fst32_f64_pmseg_keep,
                      &x87_fst32_f64_lin_keep, &x87_fst32_f64_none_keep},
                     {&x87_fst32_mix_pm_keep, &x87_fst32_mix_pmseg_keep,
                      &x87_fst32_mix_lin_keep, &x87_fst32_mix_none_keep}},
                    {{&x87_fst32_f32_pm_pop, &x87_fst32_f32_pmseg_pop,
                      &x87_fst32_f32_lin_pop, &x87_fst32_f32_none_pop},
                     {&x87_fst32_f64_pm_pop, &x87_fst32_f64_pmseg_pop,
                      &x87_fst32_f64_lin_pop, &x87_fst32_f64_none_pop},
                     {&x87_fst32_mix_pm_pop, &x87_fst32_mix_pmseg_pop,
                      &x87_fst32_mix_lin_pop, &x87_fst32_mix_none_pop}},
                    {{&x87_fst64_f32_pm_keep, &x87_fst64_f32_pmseg_keep,
                      &x87_fst64_f32_lin_keep, &x87_fst64_f32_none_keep},
                     {&x87_fst64_f64_pm_keep, &x87_fst64_f64_pmseg_keep,
                      &x87_fst64_f64_lin_keep, &x87_fst64_f64_none_keep},
                     {&x87_fst64_mix_pm_keep, &x87_fst64_mix_pmseg_keep,
                      &x87_fst64_mix_lin_keep, &x87_fst64_mix_none_keep}},
                    {{&x87_fst64_f32_pm_pop, &x87_fst64_f32_pmseg_pop,
                      &x87_fst64_f32_lin_pop, &x87_fst64_f32_none_pop},
                     {&x87_fst64_f64_pm_pop, &x87_fst64_f64_pmseg_pop,
                      &x87_fst64_f64_lin_pop, &x87_fst64_f64_none_pop},
                     {&x87_fst64_mix_pm_pop, &x87_fst64_mix_pmseg_pop,
                      &x87_fst64_mix_lin_pop, &x87_fst64_mix_none_pop}}};
                for (u32 form = 0; form < X87_ARITH32; ++form)
                for (u32 bank = 0; bank < 3; ++bank)
                for (u32 note = 0; note < 4; ++note)
                    if (!define_x87(x87_body[form][bank][note], x87_body_warm[form][bank][note], *bodies[form][bank][note]))
                        return;
#define X87_ARITH_OPS(W, B, N, S) {&x87_arith##W##_##B##_##N##_add##S, \
    &x87_arith##W##_##B##_##N##_mul##S, &x87_arith##W##_##B##_##N##_sub##S, \
    &x87_arith##W##_##B##_##N##_subr##S, &x87_arith##W##_##B##_##N##_div##S, \
    &x87_arith##W##_##B##_##N##_divr##S}
#define X87_ARITH_BANK(W, B, S) {X87_ARITH_OPS(W, B, pm, S), X87_ARITH_OPS(W, B, pmseg, S), \
    X87_ARITH_OPS(W, B, lin, S), X87_ARITH_OPS(W, B, none, S)}
#define X87_ARITH_FORM(W, S) {X87_ARITH_BANK(W, f32, S), X87_ARITH_BANK(W, f64, S), \
    X87_ARITH_BANK(W, mix, S)}
                // operand: m32, m64, m32int, m16int
                const a64_fragment *const arith[4][3][4][6] = {
                    X87_ARITH_FORM(32, _r32), X87_ARITH_FORM(64, ), X87_ARITH_FORM(32, _i32),
                    X87_ARITH_FORM(32, _i16)};
#undef X87_ARITH_FORM
#undef X87_ARITH_BANK
#undef X87_ARITH_OPS
                static constexpr u32 arith_form[4] = {X87_ARITH32, X87_ARITH64, X87_IARITH32,
                                                      X87_IARITH16};
                for (u32 width = 0; width < 4; ++width)
                for (u32 bank = 0; bank < 3; ++bank)
                for (u32 note = 0; note < 4; ++note)
                for (u32 op = 0; op < 6; ++op)
                    if (!define_x87(x87_body[arith_form[width] + op][bank][note], x87_body_warm[arith_form[width] + op][bank][note],
                                         *arith[width][bank][note][op]))
                        return;
#define X87_ARITHR_OPS(B, N, F) {&x87_arithr_##B##_##N##_add_##F, &x87_arithr_##B##_##N##_mul_##F, \
    &x87_arithr_##B##_##N##_sub_##F, &x87_arithr_##B##_##N##_subr_##F, \
    &x87_arithr_##B##_##N##_div_##F, &x87_arithr_##B##_##N##_divr_##F}
#define X87_ARITHR_NOTE(B, N) {X87_ARITHR_OPS(B, N, st0), X87_ARITHR_OPS(B, N, sti), \
    X87_ARITHR_OPS(B, N, pop)}
#define X87_ARITHR_BANK(B) {X87_ARITHR_NOTE(B, pm), X87_ARITHR_NOTE(B, lin), \
    X87_ARITHR_NOTE(B, none)}
                const a64_fragment *const arithr[3][3][3][6] = {
                    X87_ARITHR_BANK(f32), X87_ARITHR_BANK(f64), X87_ARITHR_BANK(mix)};
#undef X87_ARITHR_BANK
#undef X87_ARITHR_NOTE
#undef X87_ARITHR_OPS
#define X87_NOTES(F, B) {&F##_##B##_pm, &F##_##B##_lin, &F##_##B##_none}
                const a64_fragment *const fxch[3][3] = {
                    X87_NOTES(x87_fxch, f32), X87_NOTES(x87_fxch, f64), X87_NOTES(x87_fxch, mix)};
#define X87_NOTES2(F, B, V) {&F##_##B##_pm_##V, &F##_##B##_lin_##V, &F##_##B##_none_##V}
                const a64_fragment *const fldst[3][3] = {
                    X87_NOTES(x87_fldst, f32), X87_NOTES(x87_fldst, f64), X87_NOTES(x87_fldst, mix)};
                const a64_fragment *const fstst[2][3][3] = {
                    {X87_NOTES2(x87_fstst, f32, keep), X87_NOTES2(x87_fstst, f64, keep),
                     X87_NOTES2(x87_fstst, mix, keep)},
                    {X87_NOTES2(x87_fstst, f32, pop), X87_NOTES2(x87_fstst, f64, pop),
                     X87_NOTES2(x87_fstst, mix, pop)}};
#undef X87_NOTES2
#undef X87_NOTES
#define X87_NOTES4(F, B) {&F##_##B##_pm, &F##_##B##_pmseg, &F##_##B##_lin, &F##_##B##_none}
#define X87_NOTES4V(F, B, V) {&F##_##B##_pm_##V, &F##_##B##_pmseg_##V, &F##_##B##_lin_##V, \
    &F##_##B##_none_##V}
                const a64_fragment *const more[6][3][4] = {
                    {X87_NOTES4V(x87_fcom32, f32, keep_r32), X87_NOTES4V(x87_fcom32, f64, keep_r32),
                     X87_NOTES4V(x87_fcom32, mix, keep_r32)},
                    {X87_NOTES4V(x87_fcom32, f32, pop_r32), X87_NOTES4V(x87_fcom32, f64, pop_r32),
                     X87_NOTES4V(x87_fcom32, mix, pop_r32)},
                    {X87_NOTES4V(x87_fcom64, f32, keep), X87_NOTES4V(x87_fcom64, f64, keep),
                     X87_NOTES4V(x87_fcom64, mix, keep)},
                    {X87_NOTES4V(x87_fcom64, f32, pop), X87_NOTES4V(x87_fcom64, f64, pop),
                     X87_NOTES4V(x87_fcom64, mix, pop)},
                    {X87_NOTES4(x87_fild32, f32), X87_NOTES4(x87_fild32, f64),
                     X87_NOTES4(x87_fild32, mix)},
                    {X87_NOTES4(x87_fild64, f32), X87_NOTES4(x87_fild64, f64),
                     X87_NOTES4(x87_fild64, mix)}};
                for (u32 form = 0; form < 6; ++form)
                for (u32 bank = 0; bank < 3; ++bank)
                for (u32 note = 0; note < 4; ++note)
                    if (!define_x87(x87_body[X87_FCOM32 + form][bank][note], x87_body_warm[X87_FCOM32 + form][bank][note],
                                         *more[form][bank][note]))
                        return;
                // FICOM/FICOMP m32int, m16int, FILD m16.
                const a64_fragment *const integer[5][3][4] = {
                    {X87_NOTES4V(x87_fcom32, f32, keep_i32), X87_NOTES4V(x87_fcom32, f64, keep_i32),
                     X87_NOTES4V(x87_fcom32, mix, keep_i32)},
                    {X87_NOTES4V(x87_fcom32, f32, pop_i32), X87_NOTES4V(x87_fcom32, f64, pop_i32),
                     X87_NOTES4V(x87_fcom32, mix, pop_i32)},
                    {X87_NOTES4V(x87_fcom32, f32, keep_i16), X87_NOTES4V(x87_fcom32, f64, keep_i16),
                     X87_NOTES4V(x87_fcom32, mix, keep_i16)},
                    {X87_NOTES4V(x87_fcom32, f32, pop_i16), X87_NOTES4V(x87_fcom32, f64, pop_i16),
                     X87_NOTES4V(x87_fcom32, mix, pop_i16)},
                    {X87_NOTES4(x87_fild16, f32), X87_NOTES4(x87_fild16, f64),
                     X87_NOTES4(x87_fild16, mix)}};
                for (u32 form = 0; form < 5; ++form)
                for (u32 bank = 0; bank < 3; ++bank)
                for (u32 note = 0; note < 4; ++note)
                    if (!define_x87(x87_body[X87_FICOM32 + form][bank][note], x87_body_warm[X87_FICOM32 + form][bank][note],
                                         *integer[form][bank][note]))
                        return;
#undef X87_NOTES4V
#undef X87_NOTES4
#define X87_FIST(B, N) {&x87_fist_##B##_##N##_keep_w32, &x87_fist_##B##_##N##_pop_w32, \
    &x87_fist_##B##_##N##_pop_w64, &x87_fist_##B##_##N##_keep_w16, &x87_fist_##B##_##N##_pop_w16}
#define X87_FIST_BANK(B) {X87_FIST(B, pm), X87_FIST(B, pmseg), X87_FIST(B, lin), \
    X87_FIST(B, none)}
                // FIST m32, FISTP m32, FISTP m64, FIST m16, FISTP m16
                const a64_fragment *const fist[3][4][5] = {
                    X87_FIST_BANK(f32), X87_FIST_BANK(f64), X87_FIST_BANK(mix)};
#undef X87_FIST_BANK
#undef X87_FIST
                const a64_fragment *const fldcw[3] = {&x87_fldcw_f32, &x87_fldcw_f64,
                                                      &x87_fldcw_mix};
                for (u32 bank = 0; bank < 3; ++bank)
                for (u32 note = 0; note < 4; ++note) {
                    for (u32 form = 0; form < 3; ++form)
                        if (!define_x87(x87_body[X87_FIST32 + form][bank][note], x87_body_warm[X87_FIST32 + form][bank][note],
                                             *fist[bank][note][form]))
                            return;
                    if (!define_x87(x87_body[X87_FIST16][bank][note], x87_body_warm[X87_FIST16][bank][note], *fist[bank][note][3]) ||
                        !define_x87(x87_body[X87_FISTP16][bank][note], x87_body_warm[X87_FISTP16][bank][note],
                                         *fist[bank][note][4]))
                        return;
                    if (!define_x87(x87_body[X87_FLDCW][bank][note], x87_body_warm[X87_FLDCW][bank][note], *fldcw[bank]) ||
                        !define_x87(x87_body[X87_FNSTCW][bank][note], x87_body_warm[X87_FNSTCW][bank][note], x87_fnstcw) ||
                        !define_x87(x87_body[X87_FNSTSW][bank][note], x87_body_warm[X87_FNSTSW][bank][note], x87_fnstsw_m16))
                        return;
                }
#define X87_UNARY(F, B, V) {&F##_##B##_pm##V, &F##_##B##_lin##V, &F##_##B##_none##V}
                const a64_fragment *const fchs[3][3] = {X87_UNARY(x87_fsign, f32, _chs),
                    X87_UNARY(x87_fsign, f64, _chs), X87_UNARY(x87_fsign, mix, _chs)};
                const a64_fragment *const fabs_[3][3] = {X87_UNARY(x87_fsign, f32, _abs),
                    X87_UNARY(x87_fsign, f64, _abs), X87_UNARY(x87_fsign, mix, _abs)};
                const a64_fragment *const fsqrt[3][3] = {X87_UNARY(x87_fsqrt, f32, ),
                    X87_UNARY(x87_fsqrt, f64, ), X87_UNARY(x87_fsqrt, mix, )};
                const a64_fragment *const ffree[3][3] = {X87_UNARY(x87_ffree, f32, ),
                    X87_UNARY(x87_ffree, f64, ), X87_UNARY(x87_ffree, mix, )};
                const a64_fragment *const fldc[3][3] = {X87_UNARY(x87_fldc, f32, ),
                    X87_UNARY(x87_fldc, f64, ), X87_UNARY(x87_fldc, mix, )};
                const a64_fragment *const frndint[3][3] = {X87_UNARY(x87_frndint, f32, ),
                    X87_UNARY(x87_frndint, f64, ), X87_UNARY(x87_frndint, mix, )};
                const a64_fragment *const ftst[3][3] = {X87_UNARY(x87_ftst, f32, ),
                    X87_UNARY(x87_ftst, f64, ), X87_UNARY(x87_ftst, mix, )};
                const a64_fragment *const fxam[3][3] = {X87_UNARY(x87_fxam, f32, ),
                    X87_UNARY(x87_fxam, f64, ), X87_UNARY(x87_fxam, mix, )};
#define X87_FCOMI(B, N) {&x87_fcomi_##B##_##N##_signal_keep, &x87_fcomi_##B##_##N##_quiet_keep, \
    &x87_fcomi_##B##_##N##_signal_pop, &x87_fcomi_##B##_##N##_quiet_pop}
#define X87_FCOMI_BANK(B) {X87_FCOMI(B, pm), X87_FCOMI(B, lin), X87_FCOMI(B, none)}
                // FCOMI, FUCOMI, FCOMIP, FUCOMIP
                const a64_fragment *const fcomi[3][3][4] = {
                    X87_FCOMI_BANK(f32), X87_FCOMI_BANK(f64), X87_FCOMI_BANK(mix)};
#undef X87_FCOMI_BANK
#undef X87_FCOMI
#define X87_FCMOV(B, N) {&x87_fcmov_##B##_##N##_b, &x87_fcmov_##B##_##N##_e, \
    &x87_fcmov_##B##_##N##_be, &x87_fcmov_##B##_##N##_u, &x87_fcmov_##B##_##N##_nb, \
    &x87_fcmov_##B##_##N##_ne, &x87_fcmov_##B##_##N##_nbe, &x87_fcmov_##B##_##N##_nu}
#define X87_FCMOV_BANK(B) {X87_FCMOV(B, pm), X87_FCMOV(B, lin), X87_FCMOV(B, none)}
                const a64_fragment *const fcmov[3][3][8] = {
                    X87_FCMOV_BANK(f32), X87_FCMOV_BANK(f64), X87_FCMOV_BANK(mix)};
#undef X87_FCMOV_BANK
#undef X87_FCMOV
                // FINCSTP, FDECSTP, FNOP
                const a64_fragment *const stack_move[3][3] = {
                    {&x87_fstp_move_pm_inc, &x87_fstp_move_pm_dec, &x87_fstp_move_pm_nop},
                    {&x87_fstp_move_lin_inc, &x87_fstp_move_lin_dec, &x87_fstp_move_lin_nop},
                    {&x87_fstp_move_none_inc, &x87_fstp_move_none_dec,
                     &x87_fstp_move_none_nop}};
#undef X87_UNARY
#define X87_FCOMR(B, N) {&x87_fcomr_##B##_##N##_signal_keep, &x87_fcomr_##B##_##N##_signal_pop, \
    &x87_fcomr_##B##_##N##_signal_pop2, &x87_fcomr_##B##_##N##_quiet_keep, \
    &x87_fcomr_##B##_##N##_quiet_pop, &x87_fcomr_##B##_##N##_quiet_pop2}
#define X87_FCOMR_BANK(B) {X87_FCOMR(B, pm), X87_FCOMR(B, lin), X87_FCOMR(B, none)}
                // FCOM, FCOMP, FCOMPP, FUCOM, FUCOMP, FUCOMPP
                const a64_fragment *const fcomr[3][3][6] = {
                    X87_FCOMR_BANK(f32), X87_FCOMR_BANK(f64), X87_FCOMR_BANK(mix)};
#undef X87_FCOMR_BANK
#undef X87_FCOMR
                for (u32 bank = 0; bank < 3; ++bank)
                for (u32 note = 0; note < 3; ++note) {
                    if (!define_x87(x87_register[X87R_FFREE][bank][note], x87_register_warm[X87R_FFREE][bank][note],
                                         *ffree[bank][note]) ||
                        !define_x87(x87_register[X87R_FRNDINT][bank][note], x87_register_warm[X87R_FRNDINT][bank][note],
                                         *frndint[bank][note]) ||
                        !define_x87(x87_register[X87R_FTST][bank][note], x87_register_warm[X87R_FTST][bank][note],
                                         *ftst[bank][note]) ||
                        !define_x87(x87_register[X87R_FXAM][bank][note], x87_register_warm[X87R_FXAM][bank][note],
                                         *fxam[bank][note]) ||
                        !define_x87(x87_register[X87R_FINCSTP][bank][note], x87_register_warm[X87R_FINCSTP][bank][note],
                                         *stack_move[note][0]) ||
                        !define_x87(x87_register[X87R_FDECSTP][bank][note], x87_register_warm[X87R_FDECSTP][bank][note],
                                         *stack_move[note][1]) ||
                        !define_x87(x87_register[X87R_FNOP][bank][note], x87_register_warm[X87R_FNOP][bank][note],
                                         *stack_move[note][2]) ||
                        !define_x87(x87_register[X87R_FNCLEX][bank][note], x87_register_warm[X87R_FNCLEX][bank][note], x87_fnclex) ||
                        !define_x87(x87_register[X87R_FLDC][bank][note], x87_register_warm[X87R_FLDC][bank][note],
                                         *fldc[bank][note]))
                        return;
                    for (u32 form = 0; form < 6; ++form)
                        if (!define_x87(x87_register[X87R_FCOM + form][bank][note], x87_register_warm[X87R_FCOM + form][bank][note],
                                             *fcomr[bank][note][form]))
                            return;
                    for (u32 form = 0; form < 4; ++form)
                        if (!define_x87(x87_register[X87R_FCOMI + form][bank][note], x87_register_warm[X87R_FCOMI + form][bank][note],
                                             *fcomi[bank][note][form]))
                            return;
                    for (u32 condition = 0; condition < 8; ++condition)
                        if (!define_x87(x87_register[X87R_FCMOV + condition][bank][note], x87_register_warm[X87R_FCMOV + condition][bank][note],
                                             *fcmov[bank][note][condition]))
                            return;
                    if (!define_x87(x87_register[X87R_FNSTSW][bank][note], x87_register_warm[X87R_FNSTSW][bank][note], x87_fnstsw) ||
                        !define_x87(x87_register[X87R_FCHS][bank][note], x87_register_warm[X87R_FCHS][bank][note],
                                         *fchs[bank][note]) ||
                        !define_x87(x87_register[X87R_FABS][bank][note], x87_register_warm[X87R_FABS][bank][note],
                                         *fabs_[bank][note]) ||
                        !define_x87(x87_register[X87R_FSQRT][bank][note], x87_register_warm[X87R_FSQRT][bank][note],
                                         *fsqrt[bank][note]))
                        return;
                    for (u32 form = 0; form < 3; ++form)
                    for (u32 op = 0; op < 6; ++op)
                        if (!define_x87(x87_register[X87R_ARITH + form * 6 + op][bank][note], x87_register_warm[X87R_ARITH + form * 6 + op][bank][note],
                                             *arithr[bank][note][form][op]))
                            return;
                    if (!define_x87(x87_register[X87R_FXCH][bank][note], x87_register_warm[X87R_FXCH][bank][note], *fxch[bank][note]) ||
                        !define_x87(x87_register[X87R_FLDST][bank][note], x87_register_warm[X87R_FLDST][bank][note],
                                         *fldst[bank][note]) ||
                        !define_x87(x87_register[X87R_FSTST][bank][note], x87_register_warm[X87R_FSTST][bank][note],
                                         *fstst[0][bank][note]) ||
                        !define_x87(x87_register[X87R_FSTPST][bank][note], x87_register_warm[X87R_FSTPST][bank][note],
                                         *fstst[1][bank][note]))
                        return;
                }
                if (!define_fragment(x87_call, x87_helper) ||
                    !define_fragment(service_thunk, x87_service_thunk) ||
                    !define_fragment(x87_run_prologue, x87_run_enter))
                    return;

#define SIMD_MMX_OPS(X) X(punpcklbw) X(punpcklwd) X(punpckldq) X(packsswb) X(pcmpgtb) \
    X(pcmpgtw) X(pcmpgtd) X(packuswb) X(punpckhbw) X(punpckhwd) X(punpckhdq) X(packssdw) \
    X(pcmpeqb) X(pcmpeqw) X(pcmpeqd) X(psrlw) X(psrld) X(psrlq) X(pmullw) X(psubusb) \
    X(psubusw) X(pand) X(paddusb) X(paddusw) X(pandn) X(psraw) X(psrad) X(pmulhw) X(psubsb) \
    X(psubsw) X(por) X(paddsb) X(paddsw) X(pxor) X(psllw) X(pslld) X(psllq) X(pmaddwd) \
    X(psubb) X(psubw) X(psubd) X(paddb) X(paddw) X(paddd) X(pminub) X(pmaxub) X(pavgb) \
    X(pavgw) X(pmulhuw) X(pminsw) X(pmaxsw) X(psadbw)
#define SIMD_MMX_REG(op) &mmx_bin_reg_##op,
#define SIMD_MMX_MEM(op) &mmx_bin_mem_##op,
#define SIMD_SSE_CMP_FORMS(W, F) &sse_cmp_##W##_##F##_eq, &sse_cmp_##W##_##F##_lt, \
    &sse_cmp_##W##_##F##_le, &sse_cmp_##W##_##F##_unord, &sse_cmp_##W##_##F##_neq, \
    &sse_cmp_##W##_##F##_nlt, &sse_cmp_##W##_##F##_nle, &sse_cmp_##W##_##F##_ord,
                const a64_fragment *const simd_bodies[SIMD_FORMS] = {
                    &mmx_move_rr64, &mmx_move_load64, &mmx_move_load32, &mmx_move_store64,
                    &mmx_move_store32, &mmx_move_gpr_in, &mmx_move_gpr_out, &mmx_emms,
                    SIMD_MMX_OPS(SIMD_MMX_REG) SIMD_MMX_OPS(SIMD_MMX_MEM)
                    & mmx_shimm_psrlw, &mmx_shimm_psraw, &mmx_shimm_psllw, &mmx_shimm_psrld,
                    &mmx_shimm_psrad, &mmx_shimm_pslld, &mmx_shimm_psrlq, &mmx_shimm_psllq,
                    &sse_move_rr64, &sse_move_load64, &sse_move_store64, &sse_move_rr128,
                    &sse_move_load128, &sse_move_load128a, &sse_move_store128,
                    &sse_move_store128a,
                    &sse_arith_reg_add, &sse_arith_reg_mul, &sse_arith_reg_sub,
                    &sse_arith_reg_div, &sse_arith_mem_add, &sse_arith_mem_mul,
                    &sse_arith_mem_sub, &sse_arith_mem_div,
                    &sse_lanes_reg_and, &sse_lanes_reg_andn, &sse_lanes_reg_or,
                    &sse_lanes_reg_xor, &sse_lanes_reg_unpcklps, &sse_lanes_reg_unpckhps,
                    &sse_lanes_reg_shufps,
                    &sse_lanes_mem_and, &sse_lanes_mem_andn, &sse_lanes_mem_or,
                    &sse_lanes_mem_xor, &sse_lanes_mem_unpcklps, &sse_lanes_mem_unpckhps,
                    &sse_lanes_mem_shufps,
                    &sse_cvtpi2ps_reg, &sse_cvtpi2ps_mem,
                    &sse_cvtps2pi_reg_round, &sse_cvtps2pi_reg_chop, &sse_cvtps2pi_mem_round,
                    &sse_cvtps2pi_mem_chop, &sse_movmsk,
                    &sse_movss_rr32, &sse_movss_load32, &sse_movss_store32,
                    &sse_arith_ss_reg_add, &sse_arith_ss_reg_mul, &sse_arith_ss_reg_sub,
                    &sse_arith_ss_reg_div, &sse_arith_ss_mem_add, &sse_arith_ss_mem_mul,
                    &sse_arith_ss_mem_sub, &sse_arith_ss_mem_div,
                    &sse_minmax_ps_reg_min, &sse_minmax_ps_reg_max, &sse_minmax_ps_mem_min,
                    &sse_minmax_ps_mem_max, &sse_minmax_ss_reg_min, &sse_minmax_ss_reg_max,
                    &sse_minmax_ss_mem_min, &sse_minmax_ss_mem_max,
                    SIMD_SSE_CMP_FORMS(ps, reg) SIMD_SSE_CMP_FORMS(ps, mem)
                    SIMD_SSE_CMP_FORMS(ss, reg) SIMD_SSE_CMP_FORMS(ss, mem)
                    & sse_sqrt_ps_reg, &sse_sqrt_ps_mem, &sse_sqrt_ss_reg, &sse_sqrt_ss_mem,
                    &sse_rcp_ps_reg_rcp, &sse_rcp_ps_reg_rsqrt, &sse_rcp_ps_mem_rcp,
                    &sse_rcp_ps_mem_rsqrt, &sse_rcp_ss_reg_rcp, &sse_rcp_ss_reg_rsqrt,
                    &sse_rcp_ss_mem_rcp, &sse_rcp_ss_mem_rsqrt,
                    &sse_cvtss2si_reg_round, &sse_cvtss2si_reg_chop, &sse_cvtss2si_mem_round,
                    &sse_cvtss2si_mem_chop, &sse_cvtsi2ss_reg, &sse_cvtsi2ss_mem,
                    &sse_mxcsr_load, &sse_mxcsr_store, &sse_sfence,
                    &sse_comiss_reg_signal, &sse_comiss_reg_quiet, &sse_comiss_mem_signal,
                    &sse_comiss_mem_quiet, &mmx_pshufw_reg, &mmx_pshufw_mem};
#undef SIMD_SSE_CMP_FORMS
#undef SIMD_MMX_MEM
#undef SIMD_MMX_REG
#undef SIMD_MMX_OPS
                for (u32 form = 0; form < SIMD_FORMS; ++form) {
                    const a64_fragment &body = *simd_bodies[form];
                    if (!define_fragment(simd[form], body) ||
                        (body.warm && !define_fragment(simd_warm[form], *body.warm)) ||
                        (body.hot && !define_fragment(simd_hot[form], *body.hot)))
                        return;
                    simd_checks[form] = (body.warm ? SIMD_PROVES_GUARD : 0) |
                                        (body.hot ? SIMD_PROVES_ROUNDING : 0);
                }
