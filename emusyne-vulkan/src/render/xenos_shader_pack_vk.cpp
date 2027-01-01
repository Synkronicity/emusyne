#include "render/xenos_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#include <numeric>
#include <set>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>
#if defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"
#include "render/vk_context.h"

// The Xbox 360 renderer's shader packs and saved pipeline caches.
//
// A Vulkan pipeline is built the first time a draw needs it, and the draw waits for it: on MoltenVK
// tens of milliseconds, a stutter. A game's shader pack (xenos-shader-pack.bin in its folder) keeps
// what made each pipeline it drew with, on any device: the Xenos shaders' words and the state a
// pipeline bakes in (xenos_renderer::recipe), never a device's handles. As the renderer starts,
// compile threads build them all again, in the order the game first drew with them: a driver or
// emulator update only means they are built again, and a pack works on another machine. A draw takes
// theirs (waiting where one is half built) and builds what they have not reached; what the pack
// lacks is added, and the pack written again a while after it grows, and at the end.
//
// The driver's own pipeline caches are saved as well, per game and device in the user's cache folder,
// so the threads build quicker after the first run. MoltenVK compiles under a cache's lock, so there
// each compile thread has its own and the worker its own; elsewhere they share the worker's.
namespace X = XBOX360::XENOS;

namespace {
using clock_type = std::chrono::steady_clock;

#include "xenos_shader_pack/file_format.inc" // fnv, nanoseconds; the files' headers: the pack's, the driver caches', the disc's mark

#include "xenos_shader_pack/files.inc" // cache_folder; a file read whole, written whole or not at all; a driver cache's bytes appended
} // namespace

struct xenos_renderer::shader_pack {
#include "xenos_shader_pack/pack_file.inc" // the file's shaders and recipes; save_due: when the pack and the driver caches are written
#include "xenos_shader_pack/jobs.inc" // job: a compile thread's job; rank: the order of compile work; found programs' counts; spare_full
#include "xenos_shader_pack/owed.inc" // the whole pipelines draws asked for (owed): the driver asked, most_needed, owe, used_one, missed
#include "xenos_shader_pack/lanes.inc" // the queues, a lane a thread; drop_begun; next_missing, next_slower, next_other: a rank's next job
#include "xenos_shader_pack/compiling.inc" // programs being compiled; quick jobs and their threads; programs_of; next_weighed, next_opening
#include "xenos_shader_pack/built.inc" // caches; pending, building, wanted; pipelines and halves built; opening counts; threads, loaders

#include "xenos_shader_pack/queue_moves.inc" // run, save declared; put, weigh, forward; opened_one, half_asked, arrange, drop_halves
};

#include "xenos_shader_pack/compile_thread.inc" // module_for; rank_thread; run: a compile thread: its next job taken, built, handed on

#include "xenos_shader_pack/save.inc" // contents: the file's bytes; save: the pack and the driver caches written

#include "xenos_shader_pack/open_pack.inc" // open_pack: the pack and the caches read, its jobs queued, the threads started; wait_pack

#include "xenos_shader_pack/interp_cache.inc" // the interpreter's own driver cache opened and saved; wait_interp: its states waited for

#include "xenos_shader_pack/progress.inc" // shader_progress: how far the saved shaders are; hurry_pack: the threads on the faster cores

#include "xenos_shader_pack/pack_take.inc" // pack_wait, pack_take: a pipeline the threads built or are building; pack_note: a new recipe

#include "xenos_shader_pack/linked_waited.inc" // say_waited; linked_waited: a draw's pipeline linked of its halves once both are built

#include "xenos_shader_pack/pack_general.inc" // pack_general: a program's general variant from the threads, or asked of them

#include "xenos_shader_pack/target_states.inc" // note_long_state, note_targets: the states and target sets drawn in most; wish_open

#include "xenos_shader_pack/disc_programs.inc" // console_programs; programs_on_disc: the disc's programs queued; disc_was_read; wait_disc

#include "xenos_shader_pack/found_ahead.inc" // found programs queued ahead: forms (note_form, build_forms_ahead), open halves, exports

#include "xenos_shader_pack/note_scene.inc" // note_scene: whether a scene is drawn or the game loads

#include "xenos_shader_pack/warm_ahead.inc" // warm_ahead: found programs compiled for the driver's cache alone; build_ahead: before a batch

#include "xenos_shader_pack/general_halves.inc" // general_halves; stand_in_met; general_waited: a draw waits for its own or the general one

#include "xenos_shader_pack/pack_ahead.inc" // look_further; pack_ahead: a batch's new pipelines to the front of the threads' queues

#include "xenos_shader_pack/pack_settle.inc" // pack_vertex_compiled; pack_settle; pack_built; open_drawn; pack_weigh; pack_builds

#include "xenos_shader_pack/pack_half.inc" // pack_half: a half from the threads; interp_queue: an interpreter's state queued on them

#include "xenos_shader_pack/close_pack.inc" // close_pack: the threads stopped, the pack and the caches saved, the reports printed
#endif
