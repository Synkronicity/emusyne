#pragma once
// The WMA Pro bitstream's codebooks and band edges (xma_tables.cpp: format data, and where it is
// from).
#include "helpers/int.h"

namespace XMA::tables {

// A code: its symbol and its length in bits.
struct code {
    u16 symbol;
    u8 length;
};

// The scale factor bands' upper edges in Hz, before the sample rate makes them coefficients.
extern const u16 critical_freq[28];
// Scale factors: their first values a band at a time, each the difference from the last (symbol
// - 60); later, run-level differences to the factors carried over (scale_rl_run, scale_rl_level).
extern const code scale[121], scale_rl[120];
extern const u8 scale_rl_run[120], scale_rl_level[120];
// Coefficients past the vector-coded ones: two sets of run-level codes, a frame's set by a bit.
extern const code coef0[272], coef1[244];
extern const u16 coef0_run[272], coef0_level[272], coef1_run[244], coef1_level[244];
// Vector-coded coefficients: four, two or one a code.
extern const code vec4[127], vec2[137], vec1[101];

} // namespace XMA::tables
