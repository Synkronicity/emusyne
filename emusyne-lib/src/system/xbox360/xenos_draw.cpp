#include <chrono>
#include "helpers/emu_rdtsc.h"
#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <deque>
#include <limits>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xenos_draw.h"
#include "xenos_export.h"
#include "xenos_texture.h"
#include "xenos_tiling.h"
#include "component/gpu/coherence/source_check.h"
#include "helpers/ram_write_log.h"
#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"
#include "xenos_dump.h"

namespace XBOX360::XENOS {

namespace {

#include "xenos_draw/helpers.inc" // EDRAM modes, index sources and vertex formats by name; fail: "not modelled yet"; an endian mode's swap

#include "xenos_draw/index_bounds.inc" // swap_as: a swap known at compile time; index_bounds: an index buffer's least and greatest index

#include "xenos_draw/unsettled.inc" // the resolves not in RAM yet that this capture sees: whether any reaches a range; the kept pages' bits
} // namespace
#include "xenos_draw/kept_pages.inc" // kept pages' bits; resolves_will_be_kept; straddled textures; textures_gathered; texture_census_now

#include "xenos_draw/store_check.inc" // XBOX360_STORE_CHECK: device writes noted, the renderer's stores into RAM checked against them
#include "xenos_draw/resolve_census.inc" // XBOX360_RESOLVE_CENSUS_AT: its address, a frame's tokens, the addresses resolves wrote
namespace {
#include "xenos_draw/pending_reads.inc" // what is pending over a draw's reads: overlaps_pending, export reads, pages taken back, kept parts

#include "xenos_draw/copy_memory.inc" // copy_memory: a range of RAM copied into the command, once a command; XBOX360_COPY_CENSUS

#include "xenos_draw/vertex_formats.inc" // the vertex formats the renderer fetches; whether every vertex fetch's index is the vertex's own

} // namespace

#include "xenos_draw/fetch_indices.inc" // a format's components; index_ranges; fetch_indices: how a fetch's index is made; fetched_extent

namespace {

#include "xenos_draw/index_range.inc" // index_range: the vertices a draw reaches; index_extent: its captured indices' least and greatest

#include "xenos_draw/region_keys.inc" // a region's key: its bytes' hash, or the last while the write log saw no store; recent keys; chunks

#include "xenos_draw/vertices.inc" // a capture's parts timed; buffers the renderer keeps; draw_extent, vertex_constant; copy_vertices

#include "xenos_draw/screen_positions.inc" // the draw being captured; samples near an edge; a draw's screen positions, fetched or computed

#include "xenos_draw/rectangles.inc" // window_offset; screen_extent: what a draw reaches; rectangle_cover: what it covers; flat_rectangle

#include "xenos_draw/draw_count.inc" // the draws captured, counted; XBOX360_TARGET_DUMP's first
#include "xenos_draw/texture_keys.inc" // type_texture_constants; texture_key: a texture's with its mips'; fetch constants known as pictures

#include "xenos_draw/copy_textures.inc" // copy_textures: the textures a shader's fetches read: RAM's, the renderer's, a pending resolve's

#include "xenos_draw/target_known.inc" // shader_usable; target_known: the render target's state both draws and resolves need modelled

#include "xenos_draw/capture_draw.inc" // capture_draw: what is not modelled refused; a draw's vertices, its extent and cover, its textures

#include "xenos_draw/capture_resolve.inc" // capture_resolve: a resolve's rectangle, its source and destination, its clears

} // namespace

#include "xenos_draw/parse_shader.inc" // shader_hash; parse_shader: a shader's words parsed, its fetches and constants listed once
#include "xenos_draw/pending_rects.inc" // a strip's place; pictures' rectangles: note_rects, written_over, rects_cover, rest_is_anothers

#include "xenos_draw/load_shader.inc" // load_shader: parsed shaders kept by their words

#include "xenos_draw/capture_export.inc" // capture_export: a memory export's command: its shader's state and streams, its destination

#include "xenos_draw/capture.inc" // capture: a draw packet's command: its registers, constants and indices, then its draw or resolve

} // namespace XBOX360::XENOS
