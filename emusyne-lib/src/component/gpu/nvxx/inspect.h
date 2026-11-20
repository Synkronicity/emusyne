#pragma once
#include "helpers/int.h"
#include "pgraph/pgraph.h"
#include "pgraph/vsh.h"
#include <string>

namespace NVxx::inspect {
enum category : u32 {
    clears = 1, opaque = 2, blended = 4, depth_only = 8, stencil_write = 16, stencil_tested = 32, blits = 64,
    reports = 128,
};
constexpr u32 category_count = 8;
const char *category_name(u32 category);
u32 category_of(const graphics::render_command &command);

std::string summary(const graphics::render_command &command);
std::string describe(const graphics::render_command &command, u32 program_id = 0, u32 constants_id = 0);
std::string fragment_program(const graphics::draw_capture_t &draw);
std::string fixed_function(const graphics::draw_capture_t &draw);
std::string disassemble(const VSH::program_words &program, u32 start);
// The 192 constants.
std::string constants(const graphics::constant_block &block);
}
