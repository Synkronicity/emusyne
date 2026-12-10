#pragma once
#include "helpers/int.h"
#include <atomic>

namespace jsm {
struct render_census_counters {
    std::atomic<u64> pipelines{}, pipeline_ns{}, generic_pipelines{}, generic_pipeline_ns{}, gpu_wait_ns{}, service_ns{};
    std::atomic<u64> draws{}, textures{}, texture_ns{}, texture_bytes{}, render_busy_ns{}, queue_wait_ns{};
    // The service calls' time by the thread that made them (0 the machine's, 1 the pull job's) and their kind.
    std::atomic<u64> service_by_ns[2][8]{};
    // Render scale changes the renderer made (every target remade at the new size) and the last one's time.
    std::atomic<u64> scale_changes{}, scale_change_ns{};
};
inline render_census_counters render_census;
}
