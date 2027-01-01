#include "render/xenos_renderer_vk.h"

#ifdef JSM_VULKAN
#include <cstdarg>
#include <algorithm>
#include <bit>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#include <thread>
#include <tuple>
#include <deque>
#include <unordered_set>
#include <type_traits>
#include <utility>

#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"
#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "render/vk_context.h"
#include "render/xenos_shader_interp.h"
#include "render/xenos_zpd_reuse.h"
#include "system/xbox360/xenos_cp.h"
#include "system/xbox360/xenos_texture.h"
#include "system/xbox360/xenos_tiling.h"
#include "vma/vk_mem_alloc.h"
#include "render/xenos_recorder_calls_vk.h"
#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"

namespace {

#include "xenos_renderer/spirv_blobs.inc" // the compiled SPIR-V, an array a shader: skeletons, the interpreter's, compute, EDRAM copies

namespace X = XBOX360::XENOS;
namespace CTX = XBOX360::XENOS::CTX;

#include "xenos_renderer/limits.inc" // target formats; where each part of a draw's constants block lies; the most bindings, commands, sets

#include "xenos_renderer/fetch_codes.inc" // a texture slot's fetch constant worked out once a draw: scale, order, code, bound, nudge

#include "xenos_renderer/write_constants.inc" // signed15; write_constants: a draw's constants block written

#include "xenos_renderer/compute_push.inc" // the compute shaders' push constants; the occlusion counts' running block; SAMPLING_STAGES

#include "xenos_renderer/place_resolve.inc" // place_resolve: where a resolve's destination goes among the kept copies; export_cuts

#include "xenos_renderer/render_jitter.inc" // XBOX360_RENDER_JITTER: random pauses on the render worker

#include "xenos_renderer/indices.inc" // push_block: a draw's push constants; gpu_swap, swap_as; convert_indices: its indices as Vulkan's

#include "xenos_renderer/floats.inc" // Xenos's 20e4 depth and 7e3 floats, half floats, to and from the host's

#include "xenos_renderer/state_maps.inc" // blend factors and functions, primitive topologies and address modes as Vulkan's

#include "xenos_renderer/barriers.inc" // XBOX360_DEBUG_FULL_BARRIERS: full_barriers, widen; image_barrier; mix: one step of a key's hash

#include "xenos_renderer/samples.inc" // samples_of; Xenos's 2x sample places; multisample_of; depth_barrier: a depth image's, told them

} // namespace

#include "xenos_renderer/worker.inc" // render_worker instantiated; start: the renderer set up, the copies' pipelines, the pack waited for

#include "xenos_renderer/poison.inc" // XBOX360_POISON: fresh buffers and images filled before use

#include "xenos_renderer/buffers.inc" // buffers pooled, made, freed; say_memory; make_room, pool_room; also say_left_out, BLOCK_FORMATS

#include "xenos_renderer/images.inc" // storable; make_image: from its pool or made; views by order, destroyed; free_made, free_image

#include "xenos_renderer/texel_helpers.inc" // texel_helpers: the threads that decode textures' bytes while the render thread records

#include "xenos_renderer/pools.inc" // the pools drained; what they give back destroyed on a thread of its own; the idle trimmed

#include "xenos_renderer/slices.inc" // kept vertex buffers' slices of an arena: slice_size, make_slice, slice_in, free_slices

#include "xenos_renderer/setup.inc" // setup: the device's ways and test switches read; layouts, pipelines and slots made; the pack opened

#include "xenos_renderer/pass_census.inc" // XBOX360_PASS_CENSUS: render passes begun by kind and their attachments' bytes

#include "xenos_renderer/submit_thread.inc" // submit_start, submit_stop: the thread that submits batches, the recorder with it

#include "xenos_renderer/fences.inc" // a fence waited for on a device that may be lost; end_oneshot; helpers_finish; queue_idle; part_done

#include "xenos_renderer/job_report.inc" // job_ended: XBOX360_JOB_MS's line for a long render job, by where its time went

#include "xenos_renderer/batches.inc" // submit_drain, await_submitted; begin_batch; a side thread's job run, waited for; drop_batch; submit

#include "xenos_renderer/teardown.inc" // teardown: the reports printed, the threads stopped, everything the renderer made destroyed

#include "xenos_renderer/export_pipeline.inc" // a memory export's compute pipeline: its key, taken from the pack or built here; make_export

#include "xenos_renderer/targets.inc" // pass_for: a render pass by formats; blendable, word_kind, color_format; extent_use; target_for

#include "xenos_renderer/render_times.inc" // XBOX360_RENDER_TIMES: a job's phases timed, summed and printed; a replay's report once a pass

#include "xenos_renderer/edram_copies.inc" // a tile's size; colour_pass; copies_ahead, copy_pipeline: copies between targets; stencil_view

#include "xenos_renderer/edram_fills.inc" // phase: the times' interval; tiles filled with one value: fill_tiles, fill_half, clear_filled

#include "xenos_renderer/edram_owed.inc" // tiles a view's resolve left owed: owe_tiles; settle_owed: the surface takes them

#include "xenos_renderer/edram_sync.inc" // edram_sync: a rectangle of a target brought up to date from the targets that hold its tiles

#include "xenos_renderer/framebuffer_for.inc" // framebuffer_for: the framebuffer of color targets and a depth target

#include "xenos_renderer/shader_modules.inc" // slot_codes; with_textures; early_tests; shader_module: a shader's module for its draw

#include "xenos_renderer/recipe.inc" // XBOX360_DEBUG_NO_ZCLIP; a recipe's key; recipe_of: a draw's recipe; general_mode; draw_inputs

#include "xenos_renderer/depth_rounds.inc" // words_cleared; depth_rounds: whether a draw's depth is rounded as EDRAM holds it

#include "xenos_renderer/pipeline.inc" // a draw's pipeline: there already, waited for from the pack's threads, or looked up and built

#include "xenos_renderer/interp_setup.inc" // the interpreter's push constants; interp_setup, interp_teardown

#include "xenos_renderer/interp_draws.inc" // interp_program: a shader's steps; sizes, idle pixels, cost; interp_pipeline: a draw's state's

#include "xenos_renderer/fixed_state.inc" // unblended_of; fixed_state_of: a recipe's state; set_state, make_state; dynamic_states

#include "xenos_renderer/make_pipeline.inc" // make_pipeline: a whole pipeline from a recipe and its modules

#include "xenos_renderer/pipeline_parts.inc" // part_key, draws_pixels; make_interp, make_part; linked_pipeline, link_halves; say_links

#include "xenos_renderer/samplers.inc" // what the host filters; sixteen_words, as16_format; sampler: a fetch constant's sampler

#include "xenos_renderer/trim_textures.inc" // trim_textures: textures long unused, or over the limit, let go between batches

#include "xenos_renderer/resolve_dumps.inc" // XBOX360_RESOLVE_DUMP: a traced resolve's picture written out, 8:8:8:8 or wide

#include "xenos_renderer/store_encoded.inc" // store_encoded: a resolve's rectangle into RAM from the GPU's encoding of its tiles

#include "xenos_renderer/target_barrier.inc" // target_barrier: a target's layout change, AMD's depth unpacked by another queue family

#include "xenos_renderer/target_dumps.inc" // XBOX360_TARGET_DUMP: dump_targets: a draw's targets copied out; write_dumps: their files

#include "xenos_renderer/edram_snapshot.inc" // host_bytes; snapshot_edram: EDRAM as a dump's seeds; seed_edram: a replay's from them

#include "xenos_renderer/retire.inc" // retire: a finished batch: its resolves into RAM, its queries and dumps, what it made freed

#include "xenos_renderer/pictures.inc" // pictures: a view by components' order, what writes changed of one, one let go, one made

#include "xenos_renderer/ram_import.inc" // write_now: a word into RAM; import_ram: RAM as one storage buffer for the GPU's query blocks

#include "xenos_renderer/occlusion_counts.inc" // settle_samples: a batch's queries into the running count; write_count_block; write_after

#include "xenos_renderer/deferred_encodes.inc" // a copy's put-off encodes: cut by pages, marked, flushed before they are read, dropped

#include "xenos_renderer/take_back.inc" // complete: the batches in flight retired; take_back: kept copies' pages into RAM, from any thread

#include "xenos_renderer/release_kept.inc" // wait_finished, complete_to; release_kept: a range's kept copies into RAM; complete_within

#include "xenos_renderer/found_programs.inc" // programs_found: programs found before their draws; program_asked; dump_found; print_early

#include "xenos_renderer/unready_plan.inc" // unready_plan: which of a batch's draws may be left out

#include "xenos_renderer/draw.inc" // draw: a batch planned, its textures decoded, its passes, resolves and draws recorded, submitted
#endif
