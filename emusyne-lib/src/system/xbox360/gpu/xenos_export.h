#pragma once
// A vertex shader's memory exports (UCODE::program::memory_export), run on the CPU. The shader
// writes a stream constant and an element index to eA and up to five elements to eM0-eM4; at an
// alloc or the program's end (UCODE step export_end) each eM written goes to memory at the
// stream's base + its element size * (the index + its number), in the stream's format, number
// format and endian (Xenia's xenos.h describes the stream constant; documentation only). These are
// mostly "compute" passes over a list of points (a GPU memory copy, particles), whose results the
// CPU or later draws read: run where the draw is taken from the ring, in its order, so a later
// fence or draw sees them. The draw itself still goes to the renderer, which ignores eA and eM.
//
// The operations are xenos_ops.glsl's (the renderer's), on the CPU, and its loops; 2D texture fetches too (the base level).
#include <span>
#include <utility>
#include <vector>

#include "helpers/int.h"
#include "xenos_ucode.h"

namespace XBOX360::XENOS {

struct export_run {
    // The vertex shader and the guards the draw's boolean constants meet.
    const UCODE::program *vs{};
    u64 met{};
    // The register file (by register number): float constants, fetch constants, the context.
    const u32 *file{};
    u8 *ram{};
    u64 ram_size{};
    // The draw: its initiator, and its indices' base and size (VGT_DMA_BASE, VGT_DMA_SIZE).
    u32 initiator{}, dma_base{}, dma_size{};
    // Before it reads RAM (its indices and vertex streams, first) or writes it (each export): the
    // command processor puts there what the GPU holds newer (resolves kept on the GPU). False with
    // `why` where the machine stops. Unset: nothing.
    bool (*touch)(void *context, u32 at, u32 bytes, char *why, size_t why_size){};
    void *touch_context{};
    // A probe (XBOX360_VS_PROBE): the shader run for the first `probe_most` of the draw's vertices
    // only, each one's position export (62) appended here; nothing written to RAM.
    std::vector<std::array<float, 4>> *probe{};
    // And its first interpolator (export 0), where set.
    std::vector<std::array<float, 4>> *probe_interp{};
    u32 probe_most{};
    // The vertices run one at a time, not together (a test's).
    bool one_at_a_time{};
    // A probe whose caller has shown that nothing a texture fetch brings in reaches the position: each texture fetch gives
    // zeros, nothing read for it.
    bool no_textures{};
    // A trial for the GPU's path (xenos_cp.cpp gpu_export): the shader run for the draw's first and
    // last vertex only, nothing touched or written; each element it would export appended here as
    // its stream's descriptor (eA.x, eA.z, eA.w) and element size in bytes, and the draw's vertex
    // indices (each once, in order) put into `indices`.
    std::vector<std::array<u32, 4>> *trial{};
    std::vector<u32> *indices{};
};

// Runs the shader for each of the draw's vertices and makes its memory exports: false with `why`
// where it needs what is not modelled. `written` gets each export's (physical address, bytes).
bool run_memory_exports(const export_run &r, std::vector<std::pair<u32, u32>> &written, u64 &vertices, char *why,
                        size_t why_size);

} // namespace XBOX360::XENOS
