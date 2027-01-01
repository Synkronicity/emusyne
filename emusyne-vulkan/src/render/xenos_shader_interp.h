#pragma once
#include <array>
#include <string>
#include <vector>

#include "helpers/int.h"
#include "system/xbox360/gpu/xenos_ucode.h"

// Xenos's shader interpreter, the CPU's half (the owner's idea, 2026-12-11: no draw left out while
// its own pipeline is built): a parsed program's steps (UCODE::step) as the fixed-size records the
// interpreter shaders run (shaders/xenos_interp.glsl gives the layout), the translator's choices
// (xenos_shader_spirv.cpp) made here once: the masks an export takes, a pixel shader's constants
// from 256, each export's output.
namespace xenos_interpreter {

constexpr u32 STEP_WORDS = 8;
// Loops nested deeper than this the interpreter does not run (xenos_interp.glsl XI_LOOPS).
constexpr u32 MAX_LOOPS = 4;

// How many turns of a do-while a draw is counted at: its end is the pixel's own (256 at most), and a draw taken for cheap can hold
// the GPU past what the system allows a submission.
constexpr u32 DO_WHILE_TURNS = 16;

// What a pixel or vertex is taken to cost, in steps: the program's, those inside a do-while DO_WHILE_TURNS times.
// With the draw's loop constants (loops), each counted loop's as often as it runs; without them once.
u32 weight(const XBOX360::XENOS::UCODE::program &program, const u32 *loops = nullptr);

// The interpreter is built in three sizes: the fewer registers a build holds, the more pixels a GPU has in work at once. The
// first runs every program, from memory; the others those of up to 10 and 20 registers that do nothing rare (xenos_interp.glsl).
enum size : u32 { ANY, SMALL, MIDDLE, SIZE_COUNT };
constexpr std::array<u32, SIZE_COUNT> REGISTERS{64, 10, 20};

// What the interpreter has to know of a program beside its steps.
struct shape {
    size fits{};      // the smallest build that runs it
    u32 registers{};  // how many of its own it uses, from register `first` on
    // The exports are registers too, before the program's own, where the end of a build finds them with nothing to pick: a pixel
    // shader's colours in 0-3 and an exported depth in 4 (`first` 1 where it writes colour 0 alone, else 4 or 5), a vertex shader's
    // position in 0, its interpolators from 1 on, export 63 behind them.
    u32 first{};
    u32 exports{}; // a vertex shader's, as xenos_interp.vert's push constants have them: `first`, how many interpolators, the
                   // register of export 63 (0: not written), 6 bits each
};

// The program's records, appended to `out`: false with `why` where the interpreter cannot run it.
bool encode(const XBOX360::XENOS::UCODE::program &program, std::vector<u32> &out, shape &made, std::string &why);

} // namespace xenos_interpreter
