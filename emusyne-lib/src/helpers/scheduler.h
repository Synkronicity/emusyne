#pragma once

#include <vector>
#include "int.h"
#include "helpers/cvec.h"

struct serialized_state;

// void* ptr, current timecode, jitter
typedef void (*scheduler_callback)(void *bound_ptr, u64 user_key, u64 current_clock, u32 jitter);

struct scheduler_event_identity {
    const u64 *device_id{};
    u32 callback_id{};

    [[nodiscard]] bool valid() const { return device_id && *device_id && callback_id; }
};

struct scheduled_bound_function { scheduler_callback func[2]; void *ptr; u32 saveinfo; };

struct premade_scheduler_list {
    struct event *next;
};

struct scheduler_event {
    i64 timecode; // Timecode can be for instance, cycle in frame

    u64 key; // user-data
    scheduled_bound_function bound_func;

    u64 id; // ID that can be used to track & delete
    scheduler_event *next;

    bool *still_sched;
    u32 tag;
    scheduler_event_identity identity{};
};

#if defined(PC_SCHEDULER_DIAG) && PC_SCHEDULER_DIAG
struct scheduler_deadline_diagnostic {
    bool enabled{};
    u64 clock_hz{};
    u64 misses{};
    u64 max_late_cycles{};

    void configure(bool requested, bool benchmark, u64 hz) {
        enabled = requested && !benchmark && hz != 0;
        clock_hz = hz;
        misses = max_late_cycles = 0;
    }
    void note(const scheduler_event &event, scheduler_callback callback,
              u64 actual, u64 late_cycles);
};
#endif

enum class scheduler_execution {
    bounded,
    event_only,
    bus_cpu_split,
};

#define SCHEDULER_DELETE_NUM 2500 // Genesis can get 1.2k going pretty easily
struct scheduler_t {
    explicit scheduler_t(u64 *in_clock);
    explicit scheduler_t(i64 *in_clock);
    ~scheduler_t();

    i64 max_block_size{};
#if defined(PC_SCHEDULER_DIAG) && PC_SCHEDULER_DIAG
    scheduler_deadline_diagnostic deadline_diagnostic{};
#endif

    scheduler_event *first_event{};
    i64 next_event_tc{-1};
    void (*deadline_changed)(void *){};
    void *deadline_changed_ptr{};
    inline void set_first_event(scheduler_event *e) {
        first_event = e;
        next_event_tc = e ? e->timecode : -1;
        if (deadline_changed) deadline_changed(deadline_changed_ptr);
    }

    struct {
        scheduler_event *items[SCHEDULER_DELETE_NUM]{};
        u32 num{};
    } to_delete{};

    scheduled_bound_function run{};

    bool in_event{};
    i64 target_cycles_left{}, target_cycle{};
    u32 *next_block_size{};
    i64 cycles_left_to_run{};
    i64 loop_start_clock{};
    i64 run_horizon{INT64_MAX};
    u64 *clock{};

    u64 id_counter = 100;

    struct reg_func_t {
        void *ptr{};
        scheduler_callback func[2]{};
        bool *still_sched{};
        scheduler_event_identity identity{};
    };
    std::vector<reg_func_t> reg_funcs;
    std::vector<bool *> reg_stills;
    struct reg_cancellation_t {
        u64 *event_id{};
        const u64 *device_id{};
        u32 slot_id{};
    };
    std::vector<reg_cancellation_t> reg_cancellations;
    void register_cancellation_pointer(u64 *event_id, const u64 *device_id = nullptr, u32 slot_id = 0);
    void register_callback(void *ptr, scheduler_callback func, scheduler_callback func_debug, bool *still_sched);
    void register_callback(scheduler_event_identity identity, void *ptr, scheduler_callback func,
        scheduler_callback func_debug, bool *still_sched);
    void serialize(serialized_state &state);
    bool validate_serialized_events(const serialized_state &state, u64 end) const;
    bool deserialize(serialized_state &state);
    void serialize_stable(serialized_state &state);
    bool deserialize_stable(serialized_state &state);
    void cancel_events_for_device(u64 device_id);
    void unregister_callbacks_for_device(u64 device_id);

    void del_event(scheduler_event *e);
    void delete_if_exist(u64 id);
    template<bool do_debug>
    u64 bind_or_run(scheduler_event *e, void *ptr, scheduler_callback func, scheduler_callback func_debug, i64 timecode,
        u64 key, bool *still_sched, scheduler_event_identity identity = {});

    u64 bind_or_run(scheduler_event *e, void *ptr, scheduler_callback func, i64 timecode, u64 key, bool *still_sched,
        scheduler_event_identity identity = {});
    void pprint_list(char *s);
    u64 add_or_run_abs(i64 timecode, u64 key, void *ptr, scheduler_callback callback, bool *still_sched,
        scheduler_event_identity identity = {});
    template<bool do_debug>
    u64 add_or_run_abs(i64 timecode, u64 key, void *ptr, scheduler_callback callback, scheduler_callback callback_debug,
        bool *still_sched, scheduler_event_identity identity = {});
    u64 only_add_abs_w_tag(i64 timecode, u64 key, void *ptr, scheduler_callback callback, bool *still_sched, u32 tag,
        scheduler_event_identity identity = {});
    u64 only_add_abs_w_tag(i64 timecode, u64 key, void *ptr, scheduler_callback callback,
        scheduler_callback callback_debug, bool *still_sched, u32 tag, scheduler_event_identity identity = {});
    u64 only_add_abs(i64 timecode, u64 key, void *ptr, scheduler_callback callback, bool *still_sched,
        scheduler_event_identity identity = {});
    u64 only_add_abs(i64 timecode, u64 key, void *ptr, scheduler_callback callback, scheduler_callback callback_debug,
        bool *still_sched, scheduler_event_identity identity = {});
    u64 add_next(u64 key, void *ptr, scheduler_callback callback, bool *still_sched,
        scheduler_event_identity identity = {});
    u64 add_next(u64 key, void *ptr, scheduler_callback callback, scheduler_callback callback_debug, bool *still_sched,
        scheduler_event_identity identity = {});
    scheduler_event *add_abs(i64 timecode, u64 key, u32 do_instant);
    template<bool do_debug = true, scheduler_execution execution = scheduler_execution::bounded>
    void run_for_cycles(u64 howmany);
    template<bool do_debug, scheduler_execution execution = scheduler_execution::bounded>
    void run_til_tag(u32 tag);
    void from_event_adjust_master_clock(i64 howmany);
    void clear();
    [[nodiscard]] inline i64 current_time() const { return static_cast<i64>(*clock); };

    u64 add_after_first_event(void *ptr, scheduler_callback callback, scheduler_callback callback_debug,
        bool *still_sched, scheduler_event_identity identity = {});

private:
    template<bool do_debug> u32 dispatch_first();
    template<bool do_debug, scheduler_execution execution, bool until_tag>
    void run_loop(u64 limit);


    scheduler_event *alloc_event(i64 timecode, u64 key, scheduler_event *next, u64 id);
    static scheduled_bound_function *bind_function(scheduler_callback func, void *ptr);
};

//void scheduler_allocate(scheduler_t*, u32 howmany);

enum scheduler_actions {
    SA_run_cycles,
    SA_keyed_function,
    SA_exit_loop
};

struct scheduler_action_return {
    scheduler_actions action;
    u64 arg;
};

scheduled_bound_function *scheduler_bind_function(scheduler_callback func, void *ptr);

namespace schedprof {
    extern bool enabled;
    void reset();
    void dump(void *stream, f64 frame_ms);
}
