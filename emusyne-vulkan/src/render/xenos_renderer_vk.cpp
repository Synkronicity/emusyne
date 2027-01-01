// Xenos's renderer on Vulkan: the command processor's batches drawn. Each section is a part of its work, in the order they
// need each other; draw.inc is a batch from its plan to its submission.
#include "render/xenos_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <set>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>

#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"
#include "render/vk_context.h"
#include "render/xenos_shader_interp.h"
#include "render/xenos_zpd_reuse.h"
#include "system/xbox360/gpu/xenos_cp.h"
#include "system/xbox360/gpu/xenos_texture.h"
#include "system/xbox360/gpu/xenos_tiling.h"
#include "vma/vk_mem_alloc.h"
#include "render/xenos_renderer_internal.h"

#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"

#include "xenos_renderer/spirv_blobs.inc" // the compiled SPIR-V, an array a shader

#include "xenos_renderer/draw_inputs.inc" // what a draw's shaders are given: constants, fetch codes, indices, push constants

#include "xenos_renderer/memory.inc" // buffers, images and slices of them: made, pooled, freed; RAM as a storage buffer; the threads that decode texels

#include "xenos_renderer/targets.inc" // render targets and the passes they are drawn in

#include "xenos_renderer/times.inc" // XBOX360_RENDER_TIMES, XBOX360_PASS_CENSUS, XBOX360_JOB_MS: where a batch's time goes

#include "xenos_renderer/edram.inc" // EDRAM's tiles between targets: copied, filled, owed, brought up to date; its snapshot

#include "xenos_renderer/setup.inc" // the renderer set up and torn down

#include "xenos_renderer/batches.inc" // a batch begun, submitted, waited for

#include "xenos_renderer/pipelines.inc" // the pipeline a draw asks for: its recipe, whole, linked or the interpreter's

#include "xenos_renderer/textures.inc" // samplers; textures' views; those long unused let go

#include "xenos_renderer/retire.inc" // a finished batch: resolves into RAM, queries, dumps, what it made freed

#include "xenos_renderer/kept.inc" // resolves kept on the GPU: encoded late, taken back into RAM when a page is wanted

#include "xenos_renderer/draw.inc" // a batch planned, its textures decoded, its passes, resolves and draws recorded, submitted
#endif
