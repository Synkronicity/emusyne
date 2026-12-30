#pragma once
#include <string>
#include <vector>

#include "helpers/int.h"
#include "system/xbox360/xenos_ucode.h"

// Xenos's shader interpreter, the CPU's half (the owner's idea, 2026-12-11: no draw left out while
// its own pipeline is built): a parsed program's steps (UCODE::step) as the fixed-size records the
// interpreter shaders run (shaders/xenos_interp.glsl gives the layout), the translator's choices
// (xenos_shader_spirv.cpp) made here once: the masks an export takes, a pixel shader's constants
// from 256, each export's output.
namespace xenos_interpreter {

constexpr u32 STEP_WORDS = 12;
// Loops nested deeper than this the interpreter does not run (xenos_interp.glsl XI_LOOPS).
constexpr u32 MAX_LOOPS = 8;

// How many turns of a do-while a draw is counted at: its end is the pixel's own (256 at most), and a draw taken for cheap can hold
// the GPU past what the system allows a submission.
constexpr u32 DO_WHILE_TURNS = 16;

// What a pixel or vertex is taken to cost, in steps: the program's, those inside a do-while DO_WHILE_TURNS times.
// With the draw's loop constants (loops), each counted loop's as often as it runs; without them once.
u32 weight(const XBOX360::XENOS::UCODE::program &program, const u32 *loops = nullptr);

// The program's records, appended to `out`: false with `why` where the interpreter cannot run it.
bool encode(const XBOX360::XENOS::UCODE::program &program, std::vector<u32> &out, std::string &why);

} // namespace xenos_interpreter
