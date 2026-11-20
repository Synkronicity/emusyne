#include <cstdio>
#include <cstdlib>

#include "helpers/scheduler.h"
#include "helpers/serialize/serialize.h"

namespace
{

void require(bool condition, const char *message) {
    if (condition) return;
    std::fprintf(stderr, "scheduler identity smoke failed: %s\n", message);
    std::exit(1);
}

void callback_a(void *, u64, u64, u32) {}
void callback_b(void *, u64, u64, u32) {}

}

int main() {
    u64 source_clock = 0;
    u64 source_device_a = 41;
    u64 source_device_b = 73;
    bool source_a_still = false;
    bool source_b_still = false;
    int source_a = 1;
    int source_b = 2;

    u64 source_a_id{}, source_b_id{}, source_idle = 1234567;
    scheduler_t source(&source_clock);
    const scheduler_event_identity source_a_identity{
        .device_id = &source_device_a,
        .callback_id = 3,
    };
    const scheduler_event_identity source_b_identity{
        .device_id = &source_device_b,
        .callback_id = 8,
    };
    source.register_callback(source_a_identity, &source_a, callback_a, callback_a, &source_a_still);
    source.register_callback(source_b_identity, &source_b, callback_b, callback_b, &source_b_still);
    source_a_id = source.only_add_abs(100, 11, &source_a, callback_a, &source_a_still, source_a_identity);
    source_b_id = source.only_add_abs(100, 22, &source_b, callback_b, &source_b_still, source_b_identity);

    source.register_cancellation_pointer(&source_a_id, &source_device_a, 1);
    source.register_cancellation_pointer(&source_idle, &source_device_a, 2);
    source.register_cancellation_pointer(&source_b_id, &source_device_b, 1);
    source.id_counter += 100;

    serialized_state state;
    state.new_section("scheduler", 1, 1);
    source.serialize_stable(state);

    u64 restored_clock = 0;
    u64 restored_device_a = 41;
    u64 restored_device_b = 73;
    bool restored_a_still = false;
    bool restored_b_still = false;
    int restored_a = 3;
    int restored_b = 4;
    u64 restored_a_id = 9000, restored_b_id = 9001, restored_idle = 9002;
    scheduler_t restored(&restored_clock);
    const scheduler_event_identity restored_a_identity{
        .device_id = &restored_device_a,
        .callback_id = 3,
    };
    const scheduler_event_identity restored_b_identity{
        .device_id = &restored_device_b,
        .callback_id = 8,
    };

    restored.register_callback(restored_b_identity, &restored_b, callback_b, callback_b, &restored_b_still);
    restored.register_callback(restored_a_identity, &restored_a, callback_a, callback_a, &restored_a_still);
    restored.register_cancellation_pointer(&restored_b_id, &restored_device_b, 1);
    restored.register_cancellation_pointer(&restored_a_id, &restored_device_a, 1);
    restored.register_cancellation_pointer(&restored_idle, &restored_device_a, 2);
    restored.register_cancellation_pointer(&restored_idle, &restored_device_a, 2);
    require(restored.reg_cancellations.size() == 3, "duplicate handle registration is harmless");
    state.iter.offset = state.sections[0].offset;
    require(restored.deserialize_stable(state), "restore by stable identity");
    require(restored.first_event && restored.first_event->bound_func.ptr == &restored_b &&
            restored.first_event->key == 22 && restored.first_event->next &&
            restored.first_event->next->bound_func.ptr == &restored_a && restored.first_event->next->key == 11,
        "registration order does not affect callback binding or equal-time queue order");
    require(restored_a_still && restored_b_still, "restored events update pending flags");

    require(restored_a_id == source_a_id && restored_b_id == source_b_id && restored_idle == 0,
        "handles restore by device and slot, including idle handles");
    require(restored.id_counter == source.id_counter && restored.next_event_tc == 100,
        "event allocator and cached deadline restore exactly");

    const auto last_byte = state.buf.back();
    state.buf.pop_back();
    state.iter.offset = state.sections[0].offset;
    auto *old_head = restored.first_event;
    require(!restored.deserialize_stable(state) && restored.first_event == old_head &&
            restored_a_id == source_a_id && restored_a_still && restored_b_still,
        "truncated state rejects without altering the queue or owner fields");
    state.buf.push_back(last_byte);

    restored.delete_if_exist(restored_a_id);
    require(!restored_a_still && restored_b_still && restored.first_event &&
            restored.first_event->bound_func.ptr == &restored_b && !restored.first_event->next,
        "restored cancellation handle removes only its event");

    u64 missing_clock = 0;
    bool missing_a_still = false;
    int missing_a = 5;
    scheduler_t missing(&missing_clock);
    missing.register_callback(restored_a_identity, &missing_a, callback_a, callback_a, &missing_a_still);
    state.iter.offset = state.sections[0].offset;
    require(!missing.deserialize_stable(state), "missing device callback rejects restore");

    restored.unregister_callbacks_for_device(restored_device_b);
    require(!restored_b_still && !restored.first_event && restored.next_event_tc == -1,
        "unregister removes the device's pending events");
    require(restored.reg_cancellations.size() == 2 && restored.reg_funcs.size() == 1,
        "unregister removes cancellation pointers before owner destruction");

    std::printf("Scheduler identity smoke: devices=%llu,%llu callbacks=3,8\n",
        static_cast<unsigned long long>(restored_device_a), static_cast<unsigned long long>(restored_device_b));
    return 0;
}
