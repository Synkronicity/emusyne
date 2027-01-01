#include <algorithm>
#include <bit>
#include <cctype>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <map>
#include <set>
#include <mutex>
#include <string>

#define XXH_INLINE_ALL
#include "helpers/emu_rdtsc.h"
#include "xenos_texture.h"
#include "vendor/xxhash/xxhash.h"
#include "helpers/ram_write_log.h"
#include "component/gpu/coherence/source_check.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xenos_cp.h"
#include "xenos_dump.h"
#include "xenos_export.h"

namespace XBOX360::XENOS {

#include "xenos_cp/opcodes.inc" // the type-3 opcodes by name; an endian mode's swap; where each constant type starts in the register file

#include "xenos_cp/reset.inc" // the kept resolves' budget (XBOX360_KEEP_MB); reset

#include "xenos_cp/ram_read.inc" // physical: a GPU address's place in RAM, the PG and WRITEBACK apertures too; ram_read: a word from it

#include "xenos_cp/trace_ms.inc" // the host's milliseconds since the first call, for the traces' lines

#include "xenos_cp/batch.inc" // the batch being recorded: if it writes RAM, when it is full, the renderer behind, a fence that can wait

#include "xenos_cp/zpd_waits.inc" // queries' results still to be written: whether one lies over a block, one more, the first of them gone

#include "xenos_cp/flush_batch.inc" // flush_batch: the batch handed to the renderer, its job noted by what it writes; XBOX360_FLUSH_CENSUS

#include "xenos_cp/wait_reasons.inc" // XBOX360_WAIT_REASONS: the waits for the renderer by kind of reason; cleared, printed

#include "xenos_cp/kept.inc" // kept resolves: handed over for a page, untrapped, left to an export, put into RAM; pending entries tidied

#include "xenos_cp/resolve_census.inc" // census_on: XBOX360_RESOLVE_CENSUS's frames

#include "xenos_cp/constants_coming.inc" // constants loaded from what an export has yet to write: noted, landed, named by draws, waited for

#include "xenos_cp/settle.inc" // land_pending: what is pending where the CP reads RAM put there first; settle_pending: every job waited for

#include "xenos_cp/ram_write.inc" // prompt_interrupts; ram_write: a word into RAM, now or after the GPU's writes; write_back_rptr

#include "xenos_cp/registers.inc" // write_register: a packet's write to the register file, the scratch registers' writeback; read_register

#include "xenos_cp/mmio.inc" // a posted CP_RB_WPTR taken in and run; registers reached without the lock; mmio: the CP's own through BAR0

#include "xenos_cp/late.inc" // the hold log; INTERRUPTs' waits counted; late writes made and interrupts raised after their jobs; retry

#include "xenos_cp/stream.inc" // a stream's words: those left, one read the slow way, a run of them in place in RAM; write_registers

#include "xenos_cp/ring.inc" // run: the ring from rptr to wptr; indirect buffers, one held at a wait; packet: one packet by its type

#include "xenos_cp/type3.inc" // type3: waits and polls, memory and event writes, queries, constants, shader loads, bins, INTERRUPT, draws

#include "xenos_cp/draw.inc" // request_capture; draw: a draw packet's draw or resolve, a capture begun and ended round it, its dump

#include "xenos_cp/exports.inc" // memory exports on the GPU: whether one's place takes nothing from a texture, gpu_export, keep_export

#include "xenos_cp/draw_packet.inc" // draw_packet: a memory export first, shader probes, the capture, traces, a resolve kept or waited for

#include "xenos_cp/hand_over.inc" // hand_over: the recorded commands to the renderer, and with `settle` waited for

} // namespace XBOX360::XENOS
