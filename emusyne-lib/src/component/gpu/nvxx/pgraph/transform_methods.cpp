#include <cmath>
#include "../nvxx.h"
#include <cstring>

namespace NVxx {
namespace {
void store_constant(graphics &pgraph, u32 at, u32 parameter) {
    if (at < pgraph.transform_constants.size()) pgraph.transform_constants[at] = parameter;
    pgraph.constant_blocks.written = true;
}
}

core::method_outcome core::transform_method(u32 method, u32 parameter) {
    // Transform program and constant uploads: each advances its load pointer after a complete
    // 4-dword row.
    if (method >= 0x0b00 && method <= 0x0b7c) {
        const u32 slot = (method - 0x0b00) / 4;
        const u32 program_word = (pgraph.transform_program_load * 4) + (slot % 4);
        if (program_word < pgraph.transform_program.size()) pgraph.transform_program[program_word] = parameter;
        pgraph.program_blocks.written = true;
        if (slot % 4 == 3) ++pgraph.transform_program_load;
        return method_outcome::applied;
    }
    if (method >= 0x0b80 && method <= 0x0bfc) {
        const u32 slot = (method - 0x0b80) / 4;
        store_constant(pgraph, (pgraph.transform_constant_load * 4) + (slot % 4), parameter);
        if (slot % 4 == 3) ++pgraph.transform_constant_load;
        return method_outcome::applied;
    }
    if (method == 0x1e9c) {
        pgraph.transform_program_load = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1ea0) {
        pgraph.transform_program_start = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1ea4) {
        pgraph.transform_constant_load = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1e94) {
        pgraph.transform_execution_mode = parameter;
        return method_outcome::applied;
    }
    // SET_TRANSFORM_DATA: the four words of v0 the vertex-state program reads.
    if (method >= 0x1e80 && method <= 0x1e8c) {
        pgraph.vertex_state_v0[(method - 0x1e80) / 4] = parameter;
        return method_outcome::applied;
    }
    // Fixed-function matrix uploads: the XF context rows the vertex programs read.
    if (method >= 0x0440 && method < 0x0480) { // SET_PROJECTION_MATRIX
        const u32 slot = (method - 0x0440) / 4;
        store_constant(pgraph, ((0x04 + slot / 4) * 4) + (slot % 4), parameter);
        return method_outcome::applied;
    }
    if (method >= 0x0480 && method < 0x0580) { // SET_MODEL_VIEW_MATRIX
        const u32 slot = (method - 0x0480) / 4;
        store_constant(pgraph, ((0x08 + (slot / 16) * 8 + (slot % 16) / 4) * 4) + ((slot % 16) % 4), parameter);
        return method_outcome::applied;
    }
    if (method >= 0x0580 && method < 0x0680) { // SET_INVERSE_MODEL_VIEW_MATRIX
        const u32 slot = (method - 0x0580) / 4;
        store_constant(pgraph, ((0x0c + (slot / 16) * 8 + (slot % 16) / 4) * 4) + ((slot % 16) % 4), parameter);
        return method_outcome::applied;
    }
    if (method >= 0x0680 && method < 0x06c0) { // SET_COMPOSITE_MATRIX
        const u32 slot = (method - 0x0680) / 4;
        store_constant(pgraph, ((0x00 + slot / 4) * 4) + (slot % 4), parameter);
        return method_outcome::applied;
    }
    // The viewport lives in the XF context too: offset in c59 (XFCTX_VPOFF), scale in c58
    // (XFCTX_VPSCL), where programs read it to take clip space to the screen.
    if (method >= 0x0a20 && method <= 0x0a2c) {
        pgraph.transform_constants[59 * 4 + (method - 0x0a20) / 4] = parameter;
        pgraph.constant_blocks.written = true;
        return method_outcome::applied;
    }
    if (method >= 0x0af0 && method <= 0x0afc) {
        pgraph.transform_constants[58 * 4 + (method - 0x0af0) / 4] = parameter;
        pgraph.constant_blocks.written = true;
        return method_outcome::applied;
    }
    if (method == 0x1e90) {
        // LAUNCH_TRANSFORM_PROGRAM: run the program as the vertex-state (XVSS)
        // pass. Its outputs become the transform constants.
        auto &vsh = pgraph.vsh;
        for (u32 i = 0; i < 192; ++i) for (u32 j = 0; j < 4; ++j) std::memcpy(&vsh.c[i][j], &pgraph.transform_constants[i * 4 + j], 4);
        for (u32 i = 0; i < 16; ++i) vsh.v[i] = {0, 0, 0, 0};
        for (u32 i = 0; i < 4; ++i) std::memcpy(&vsh.v[0][i], &pgraph.vertex_state_v0[i], 4);
        vsh.a0 = {0, 0, 0, 0};
        for (u32 k = 0; k < 12; ++k) vsh.o[k] = {0, 0, 0, 0};
        vsh.run(pgraph.transform_program, pgraph.transform_program_start);
        // Outputs: o-registers and any writable-constant writes both become
        // the constant block.
        for (u32 i = 0; i < 192; ++i) for (u32 j = 0; j < 4; ++j) std::memcpy(&pgraph.transform_constants[i * 4 + j], &vsh.c[i][j], 4);
        for (u32 i = 0; i < 12; ++i) for (u32 j = 0; j < 4; ++j) std::memcpy(&pgraph.transform_constants[i * 4 + j], &vsh.o[i][j], 4);
        pgraph.constant_blocks.written = true;
        return method_outcome::applied;
    }
    return method_outcome::not_mine;
}
}
