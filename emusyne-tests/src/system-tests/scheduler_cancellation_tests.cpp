#include "helpers/serialize/serialize.h"
#include "system/gba/gba_bus.h"
#include "system/nds/nds_bus.h"
#include "system/ngp/ngp_bus.h"
#include "system/snes/snes_bus.h"
#include "system/genesis/genesis_bus.h"
#include "system/genesis/mars/mars.h"
#include "system/ps1/ps1_bus.h"
#include "system/ps1/peripheral/ps1_memcard.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <type_traits>
#include <vector>

namespace {
unsigned checks{};
#define CHECK(expr) do { ++checks; if (!(expr)) { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while (0)

struct slot {
    u64 *id;
    bool *live;
    scheduler_t::reg_func_t binding;
};

slot with_flag(scheduler_t &s, u64 &id, bool &live, bool *callback_flag = nullptr)
{
    if (!callback_flag) callback_flag = &live;
    for (const auto &r : s.reg_funcs)
        if (r.still_sched == callback_flag) return {&id, &live, r};
    CHECK(false);
    return {};
}

slot with_callback(scheduler_t &s, u64 &id, scheduler_callback callback)
{
    for (const auto &r : s.reg_funcs)
        if (r.func[0] == callback) return {&id, nullptr, r};
    CHECK(false);
    return {};
}

std::vector<slot> slots(GBA::core &s)
{
    std::vector<slot> result;
    for (auto &t : s.timer)
        result.push_back(with_flag(s.scheduler, t.sch_id, t.sch_scheduled_still, &s.timer[0].sch_scheduled_still));
    result.push_back(with_flag(s.scheduler, s.cart.RTC.sch_id, s.cart.RTC.sch_still));
    return result;
}
std::vector<slot> slots(NDS::core &s)
{
    std::vector<slot> result;
    for (auto &t : s.timer7)
        result.push_back(with_flag(s.scheduler, t.sch_id, t.sch_scheduled_still, &s.timer7[0].sch_scheduled_still));
    for (auto &t : s.timer9)
        result.push_back(with_flag(s.scheduler, t.sch_id, t.sch_scheduled_still, &s.timer9[0].sch_scheduled_still));
    for (auto &ch : s.apu.CH) result.push_back(with_flag(s.scheduler, ch.schedule_id, ch.scheduled));
    result.push_back(with_flag(s.scheduler, s.cart.sch_id, s.cart.sch_sch));
    result.push_back(with_callback(s.scheduler, s.spi.irq_id, &NDS::core::SPI_irq<false>));
    result.push_back(with_callback(s.scheduler, s.io.rtc.sch_id, &NDS::core::RTC_tick<false>));
    return result;
}
std::vector<slot> slots(NGP::core &s)
{
    auto &c = s.cpu;
    std::vector<slot> result{with_flag(s.scheduler, c.cpu.sched_id, c.cpu.sched_still)};
    for (auto &t : c.timer.t)
        result.push_back(with_flag(s.scheduler, t.sched_id, t.still_sched, &c.timer.t[0].still_sched));
    result.push_back(with_flag(s.scheduler, c.adc.sched_id, c.adc.still_sched));
    result.push_back(with_flag(s.scheduler, c.rtc.sched_id, c.rtc.still_sched));
    result.push_back(with_flag(s.scheduler, c.wdt.sched_id, c.wdt.still_sched));
    result.push_back(with_flag(s.scheduler, s.apu.sched_id, s.apu.still_sched));
    return result;
}
std::vector<slot> slots(SNES::core &s)
{
    return {
        with_flag(s.scheduler, s.r5a22.dma.sched.id, s.r5a22.dma.sched.still),
        with_flag(s.scheduler, s.r5a22.status.auto_joypad.sch_id, s.r5a22.status.auto_joypad.still_sched),
        with_flag(s.scheduler, s.apu.dsp.noise.sch_id, s.apu.dsp.noise.sch_still),
        with_flag(s.scheduler, s.ppu.hirq.sched_id, s.ppu.hirq.still_sched),
    };
}
std::vector<slot> slots(genesis::core &s)
{
    CHECK(s.mars);
    std::vector<slot> result;
    for (auto *cpu : {&s.mars->msh2, &s.mars->ssh2}) {
        result.push_back(with_flag(s.scheduler, cpu->frt.sch_id, cpu->frt.sch_running));
        result.push_back(with_flag(s.scheduler, cpu->wdt.sch_id, cpu->wdt.sch_running));
        result.push_back(with_flag(s.scheduler, cpu->bsc.sch_id, cpu->bsc.sch_running));
    }
    return result;
}
std::vector<slot> slots(PS1::core &s)
{
    std::vector<slot> result;
    for (auto &t : s.timers) result.push_back(with_flag(s.scheduler, t.overflow.sched_id, t.overflow.still_sched));
    for (auto &ch : s.dma.channels) {
        result.push_back(with_flag(s.scheduler, ch.dreq_sched_id, ch.dreq_sched));
        result.push_back(with_flag(s.scheduler, ch.chop_sched_id, ch.chop_sched));
        result.push_back(with_flag(s.scheduler, ch.done_sched_id, ch.done_sched));
    }
    result.push_back(with_flag(s.scheduler, s.mdec.decode_sched_id, s.mdec.decode_sched));
    result.push_back(with_flag(s.scheduler, s.spu.FIFO.sch_id, s.spu.FIFO.still_sch));
    result.push_back(with_flag(s.scheduler, s.cdrom.read.sched_id, s.cdrom.read.still_sched));
    result.push_back(with_flag(s.scheduler, s.cdrom.CMD.sched_id, s.cdrom.CMD.still_sched));
    result.push_back(with_flag(s.scheduler, s.cdrom.pending.sched_id, s.cdrom.pending.still_sched));
    result.push_back(with_flag(s.scheduler, s.sio0.sch_id, s.sio0.still_sched));
    return result;
}

template<class T> void register_events(T &s) { s.register_scheduler_callbacks(); }
void register_events(GBA::core &s) { s.reset(); s.scheduler.clear(); }
void register_events(NDS::core &s) { s.jsm.fast_boot = false; s.reset(); s.scheduler.clear(); }
void register_events(genesis::core &s) { s.mars->register_scheduler_callbacks(); }

template<class T> struct machine {
    std::unique_ptr<T> sys;
    template<class... Args> explicit machine(Args... args) : sys(std::make_unique<T>(args...)) {
        if constexpr (std::is_same_v<T, GBA::core> || std::is_same_v<T, NDS::core>) sys->describe_io();
    }
    ~machine() { sys->scheduler.clear(); }
};

unsigned event_count(const scheduler_t &s)
{
    unsigned n = 0;
    for (auto *e = s.first_event; e; e = e->next) ++n;
    return n;
}
const scheduler_event *find_event(const scheduler_t &s, u64 id)
{
    for (auto *e = s.first_event; e; e = e->next) if (e->id == id) return e;
    return nullptr;
}
void queue(scheduler_t &s, const std::vector<slot> &owners, bool sparse)
{
    s.clear();
    for (size_t i = 0; i < owners.size(); ++i) {
        const auto &o = owners[i];
        *o.id = 1234567; // Expired handles must load as zero, including handles without a live flag.
        if (o.live) *o.live = false;
        if (sparse && (i & 1)) continue;
        *o.id = s.only_add_abs(1000 + i * 100, i, o.binding.ptr, o.binding.func[0], o.binding.func[1],
                              o.live, o.binding.identity);
    }
    s.id_counter += 20; // Preserve the allocator even when later events were cancelled.
}

// Use each real system's declarations and callbacks, but do not execute guest code.
// A new destination instance catches accidentally restoring source host pointers.
void roundtrip(scheduler_t &from, scheduler_t &to, const std::vector<slot> &a,
               const std::vector<slot> &b, bool stable)
{
    CHECK(a.size() == b.size());
    CHECK(from.reg_cancellations.size() == a.size());
    CHECK(to.reg_cancellations.size() == b.size());
    for (const auto &o : a)
        CHECK(std::any_of(from.reg_cancellations.begin(), from.reg_cancellations.end(),
                         [&](const auto &r) { return r.event_id == o.id; }));
    for (const bool sparse : {false, true}) {
        queue(from, a, sparse);
        serialized_state state;
        state.new_section("scheduler", 0, 1);
        if (stable) from.serialize_stable(state); else from.serialize(state);
        to.id_counter = 9000;
        queue(to, b, false);
        state.iter.offset = 0;
        CHECK(stable ? to.deserialize_stable(state) : to.deserialize(state));
        CHECK(to.id_counter == from.id_counter);
        CHECK(event_count(to) == event_count(from));
        CHECK(to.next_event_tc == from.next_event_tc);
        for (size_t i = 0; i < a.size(); ++i) {
            const bool pending = !sparse || !(i & 1);
            CHECK(*b[i].id == (pending ? *a[i].id : 0));
            if (b[i].live) CHECK(*b[i].live == pending);
            if (!pending) continue;
            const auto *event = find_event(to, *b[i].id);
            CHECK(event && event->bound_func.ptr == b[i].binding.ptr && event->key == i);
        }
        // Cancel in reverse order, including idle handles, and check unrelated events survive.
        unsigned remaining = event_count(to);
        for (size_t i = b.size(); i-- > 0;) {
            const bool pending = !sparse || !(i & 1);
            to.delete_if_exist(*b[i].id);
            remaining -= pending;
            CHECK(event_count(to) == remaining);
            CHECK(!find_event(to, *b[i].id));
            if (b[i].live) CHECK(!*b[i].live);
        }
        CHECK(to.next_event_tc == -1);
    }
}

template<class T, class... Args> void system_test(const char *name, Args... args)
{
    machine<T> a(args...), b(args...);
    register_events(*a.sys);
    register_events(*b.sys);
    // Repeated reset/load registrations must not duplicate handle slots.
    register_events(*a.sys);
    const auto a_slots = slots(*a.sys), b_slots = slots(*b.sys);
    roundtrip(a.sys->scheduler, b.sys->scheduler, a_slots, b_slots, false);
    std::printf("%s: %zu cancellation slots\n", name, a_slots.size());
}

void ps1_test()
{
    machine<PS1::core> a, b;
    a.sys->scheduler_device_id = b.sys->scheduler_device_id = 41;
    register_events(*a.sys); register_events(*b.sys);
    auto a_slots = slots(*a.sys);
    const auto b_slots = slots(*b.sys);
    // Stable callback and handle registries must work with different registration order.
    std::reverse(b.sys->scheduler.reg_funcs.begin(), b.sys->scheduler.reg_funcs.end());
    std::reverse(b.sys->scheduler.reg_cancellations.begin(), b.sys->scheduler.reg_cancellations.end());
    roundtrip(a.sys->scheduler, b.sys->scheduler, a_slots, b_slots, true);
    // A pending CD response's end and third step share a handle, apart from the command's start.
    for (u32 callback_id : {PS1::PSCB_cdrom_command_end, PS1::PSCB_cdrom_command_step_3}) {
        for (auto &o : a_slots) {
            if (o.id != &a.sys->cdrom.pending.sched_id) continue;
            for (const auto &r : a.sys->scheduler.reg_funcs)
                if (r.identity.callback_id == callback_id) o.binding = r;
        }
        roundtrip(a.sys->scheduler, b.sys->scheduler, a_slots, b_slots, true);
    }
    a.sys->scheduler.clear(); b.sys->scheduler.clear();

    // Exercise actual hot-plug registration/removal, not just the generic API.
    PS1::SIO::memcard card;
    card.scheduler_device_id = 73;
    card.attach(a.sys.get());
    CHECK(a.sys->scheduler.reg_cancellations.size() == a_slots.size() + 1);
    auto owners = a_slots;
    owners.push_back(with_flag(a.sys->scheduler, card.sch_id, card.still_sched));
    queue(a.sys->scheduler, owners, false);
    card.detach();
    CHECK(a.sys->scheduler.reg_cancellations.size() == a_slots.size());
    CHECK(event_count(a.sys->scheduler) == a_slots.size());
    CHECK(!card.still_sched && card.sch_id == 0);
    card.attach(a.sys.get());
    CHECK(a.sys->scheduler.reg_cancellations.size() == a_slots.size() + 1);
    card.detach();
    std::printf("PlayStation: %zu root slots plus removable peripheral\n", a_slots.size());
}

void gba_full_state_test()
{
    machine<GBA::core> a, b;
    register_events(*a.sys);
    a.sys->timer[0].write_cnt(0x80, 0, 0);
    a.sys->timer[1].write_cnt(0x81, 0, 0);
    const auto first = a.sys->timer[0].sch_id, second = a.sys->timer[1].sch_id;
    serialized_state state;
    a.sys->save_state(state);
    // The destination hasn't reset/registered yet. load_state must establish the registry itself.
    deserialize_ret ret{};
    b.sys->load_state(state, ret);
    CHECK(ret.success);
    CHECK(b.sys->timer[0].sch_id == first && b.sys->timer[1].sch_id == second);
    b.sys->timer[0].write_cnt(0, 0, 0);
    CHECK(!find_event(b.sys->scheduler, first));
    CHECK(find_event(b.sys->scheduler, second));
    CHECK(!b.sys->timer[0].sch_scheduled_still && b.sys->timer[1].sch_scheduled_still);
}

template<class T, class... Args> void full_state_handles_test(Args... args)
{
    machine<T> a(args...), b(args...);
    register_events(*a.sys);
    register_events(*b.sys);
    const auto owners = slots(*a.sys), restored = slots(*b.sys);
    queue(a.sys->scheduler, owners, true);
    b.sys->scheduler.id_counter = 9000;
    queue(b.sys->scheduler, restored, false);
    serialized_state state;
    a.sys->save_state(state);
    deserialize_ret ret{};
    b.sys->load_state(state, ret);
    CHECK(ret.success);
    CHECK(event_count(a.sys->scheduler) == event_count(b.sys->scheduler));
    for (size_t i = 0; i < owners.size(); ++i) {
        const bool pending = !(i & 1);
        CHECK(*restored[i].id == (pending ? *owners[i].id : 0));
        if (restored[i].live) CHECK(*restored[i].live == pending);
        b.sys->scheduler.delete_if_exist(*restored[i].id);
    }
    CHECK(!b.sys->scheduler.first_event);
}

void nds_cart_test()
{
    machine<NDS::core> m;
    auto &s = *m.sys;
    register_events(s);
    s.cart.write_romctrl<false>(0x80000000);
    CHECK(s.cart.sch_sch && s.cart.sch_id && find_event(s.scheduler, s.cart.sch_id));
    const auto old = s.cart.sch_id;
    serialized_state state;
    state.new_section("scheduler", 0, 1);
    s.scheduler.serialize(state);
    s.cart.sch_id = 1234567;
    state.iter.offset = 0;
    CHECK(s.scheduler.deserialize(state));
    CHECK(s.cart.sch_id == old);
    s.cart.io.romctrl.busy = 0;
    s.cart.write_romctrl<false>(0x80000000);
    CHECK(s.cart.sch_id != old && !find_event(s.scheduler, old));
    CHECK(event_count(s.scheduler) == 1 && s.cart.sch_sch);
}
} // namespace

int main()
{
    system_test<GBA::core>("GBA");
    system_test<NDS::core>("Nintendo DS");
    system_test<NGP::core>("Neo Geo Pocket", jsm::NEOGEO_POCKET_COLOR);
    system_test<SNES::core>("SNES");
    system_test<genesis::core>("32X", jsm::SEGA_32X);
    ps1_test();
    gba_full_state_test();
    full_state_handles_test<NDS::core>();
    full_state_handles_test<NGP::core>(jsm::NEOGEO_POCKET_COLOR);
    nds_cart_test();
    std::printf("Scheduler cancellation: %u checks passed\n", checks);
}
