// CMHeadphoneMotionManager, macOS 14+: samples arrive 25 or 50 a second; CoreMotion zeroes the
// heading at each connection. The first start asks macOS for Motion & Fitness access; samples only
// come while the headphones are the sound output, and stop without an error when they are not, or
// when access was refused.
#import <CoreMotion/CoreMotion.h>
#import <Foundation/Foundation.h>

#include "head_tracking.h"
#include "spatial_audio_mac.h"
#include "head_pose.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <mutex>
#include <unistd.h>

using head_tracking::state;

namespace {
u64 now_ns()
{
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

std::atomic<u32> g_state{static_cast<u32>(state::off)};
std::atomic<u32> g_generation{0};
std::atomic<i32> g_recenter{static_cast<i32>(head_anchor::take::heading)};
std::atomic<u64> g_last_sample_ns{0};
// TCC's preflight can take tens of ms.
std::atomic<i32> g_auth{-1};
std::atomic<bool> g_auth_asking{false};

std::mutex g_lock;
u32 g_streams = 0;
bool g_enabled = false, g_running = false;
state g_blocked = state::off;
state g_reported = state::off;
u64 g_started_ns = 0, g_auth_asked_ns = 0;
bool g_hinted = false, g_auth_settled = false;

head_anchor g_anchor;
f64 g_rate_from = 0.0, g_log_at = 0.0;
u32 g_rate_samples = 0;
bool g_rate_told = false;
i32 g_sensor = -1;
const bool g_log = [] {
    const char *v = std::getenv("EMUSYNE_HEAD_LOG");
    return v && *v && *v != '0';
}();

NSOperationQueue *g_queue = nil;
id g_manager = nil;
id g_listener = nil; // the manager holds it weakly

void set_state(state s) { g_state.store(static_cast<u32>(s), std::memory_order_relaxed); }
void anchor_next(head_anchor::take what) { g_recenter.store(static_cast<i32>(what), std::memory_order_relaxed); }

const char *bud(CMDeviceMotion *motion) API_AVAILABLE(macos(14.0))
{
    switch (motion.sensorLocation) {
    case CMDeviceMotionSensorLocationHeadphoneLeft: return "the left bud";
    case CMDeviceMotionSensorLocationHeadphoneRight: return "the right bud";
    default: return "the headphones";
    }
}

void take_sample(CMDeviceMotion *motion, u32 generation) API_AVAILABLE(macos(14.0))
{
    if (!motion || generation != g_generation.load(std::memory_order_acquire)) return;
    const CMQuaternion q = motion.attitude.quaternion;
    const head_quat head{q.w, q.x, q.y, q.z};
    // The stream moving to the other bud, one taken out: the new bud's frame can differ.
    const i32 sensor = static_cast<i32>(motion.sensorLocation);
    if (g_sensor >= 0 && sensor != g_sensor) g_anchor.carry(head);
    g_sensor = sensor;
    const auto what = static_cast<head_anchor::take>(g_recenter.exchange(static_cast<i32>(head_anchor::take::none),
                                                                          std::memory_order_relaxed));
    if (what != head_anchor::take::none) g_anchor.recenter(what);
    const head_angles a = g_anchor.update(head, motion.timestamp);
    spatial_renderer::publish_head(true, a.yaw, a.pitch, a.roll);
    g_last_sample_ns.store(now_ns(), std::memory_order_release);
    set_state(state::tracking);
    // the headphones send 25 or 50 a second
    if (!g_rate_told) {
        if (!g_rate_samples++) g_rate_from = motion.timestamp;
        if (motion.timestamp - g_rate_from >= 2.0) {
            std::printf("\n[head] tracking at %.0f samples a second from %s",
                        (g_rate_samples - 1) / (motion.timestamp - g_rate_from), bud(motion));
            std::fflush(stdout);
            g_rate_told = true;
        }
    }
    if (g_log && motion.timestamp - g_log_at >= 0.25) {
        constexpr f64 degrees = 180.0 / M_PI;
        g_log_at = motion.timestamp;
        std::printf("\n[head] headphones yaw %+6.1f pitch %+6.1f roll %+6.1f  ->  mixer yaw %+6.1f pitch %+6.1f roll %+6.1f",
                    motion.attitude.yaw * degrees, motion.attitude.pitch * degrees, motion.attitude.roll * degrees,
                    a.yaw, a.pitch, a.roll);
        std::fflush(stdout);
    }
}

// macOS holds an app LaunchServices started responsible for itself. Started from a shell or a
// debugger, the launching app is responsible, and its own Motion & Fitness usage description is
// what macOS checks.
bool launched_as_app()
{
    using responsible_fn = pid_t (*)(pid_t);
    static const auto responsible =
        reinterpret_cast<responsible_fn>(dlsym(RTLD_DEFAULT, "responsibility_get_pid_responsible_for_pid"));
    const pid_t self = getpid();
    if (responsible) {
        const pid_t who = responsible(self);
        if (who > 0) return who == self;
    }
    return getppid() == 1; // launchd started it
}

state unable() API_AVAILABLE(macos(14.0))
{
    static const state why = [] {
        if (!g_manager) g_manager = [[CMHeadphoneMotionManager alloc] init];
        CMHeadphoneMotionManager *manager = g_manager;
        if (!manager.deviceMotionAvailable) return state::unsupported;
        // Without the usage description macOS kills an app that starts motion updates.
        NSBundle *main = [NSBundle mainBundle];
        id usage = [main objectForInfoDictionaryKey:@"NSMotionUsageDescription"];
        if (![main.bundlePath hasSuffix:@".app"] || ![usage isKindOfClass:[NSString class]] || ![usage length])
            return state::no_bundle;
        if (!launched_as_app()) return state::not_launched;
        return state::off;
    }();
    return why;
}

void ask_authorization() API_AVAILABLE(macos(14.0))
{
    if (g_auth_asking.exchange(true, std::memory_order_acq_rel)) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        g_auth.store(static_cast<i32>([CMHeadphoneMotionManager authorizationStatus]), std::memory_order_relaxed);
        g_auth_asking.store(false, std::memory_order_release);
    });
}

bool refused(i32 auth)
{
    return auth == static_cast<i32>(CMAuthorizationStatusDenied) || auth == static_cast<i32>(CMAuthorizationStatusRestricted);
}
}

API_AVAILABLE(macos(14.0))
@interface EmusyneHeadphoneListener : NSObject <CMHeadphoneMotionManagerDelegate>
@property(nonatomic) u32 generation;
@end

@implementation EmusyneHeadphoneListener
- (void)headphoneMotionManagerDidConnect:(CMHeadphoneMotionManager *)manager
{
    // CoreMotion zeroes the heading at each connection.
    if (self.generation == g_generation.load(std::memory_order_acquire)) anchor_next(head_anchor::take::heading);
}

- (void)headphoneMotionManagerDidDisconnect:(CMHeadphoneMotionManager *)manager
{
    if (self.generation != g_generation.load(std::memory_order_acquire)) return;
    spatial_renderer::publish_head(false, 0.0f, 0.0f, 0.0f);
    g_last_sample_ns.store(0, std::memory_order_release);
    set_state(state::waiting);
}

@end

namespace {
void start() API_AVAILABLE(macos(14.0))
{
    CMHeadphoneMotionManager *manager = g_manager;
    if (!g_queue) {
        g_queue = [[NSOperationQueue alloc] init];
        g_queue.maxConcurrentOperationCount = 1;
        g_queue.qualityOfService = NSQualityOfServiceUserInteractive;
        g_queue.name = @"emusyne.head-tracking";
    }
    const u32 generation = g_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    EmusyneHeadphoneListener *listener = [[EmusyneHeadphoneListener alloc] init];
    listener.generation = generation;
    g_listener = listener;
    manager.delegate = listener;
    anchor_next(head_anchor::take::heading);
    g_last_sample_ns.store(0, std::memory_order_release);
    set_state(state::waiting);
    [g_queue addOperationWithBlock:^{
        g_sensor = -1;
        g_rate_samples = 0;
        g_rate_told = false;
    }];
    [manager startDeviceMotionUpdatesToQueue:g_queue
                                 withHandler:^(CMDeviceMotion *motion, NSError *error) {
                                     if (!error) take_sample(motion, generation);
                                 }];
    g_running = true;
    g_started_ns = now_ns();
    g_auth_asked_ns = 0;
    g_hinted = false;
}

void stop(state now) API_AVAILABLE(macos(14.0))
{
    CMHeadphoneMotionManager *manager = g_manager;
    g_generation.fetch_add(1, std::memory_order_acq_rel);
    [manager stopDeviceMotionUpdates];
    g_running = false;
    set_state(now);
    spatial_renderer::publish_head(false, 0.0f, 0.0f, 0.0f);
    [g_queue addOperationWithBlock:^{
        spatial_renderer::publish_head(false, 0.0f, 0.0f, 0.0f);
    }];
}

void reconcile()
{
    if (@available(macOS 14.0, *)) {
        if (g_streams == 0 || !g_enabled) {
            g_blocked = state::off;
            if (g_running) stop(state::off);
            else set_state(state::off);
            return;
        }
        if (g_blocked != state::off) return;
        if (const state why = unable(); why != state::off) {
            g_blocked = why;
            set_state(why);
            return;
        }
        if (spatial_renderer::followed_output() != spatial_renderer::output::headphones) {
            if (g_running) stop(state::not_headphones);
            else set_state(state::not_headphones);
            return;
        }
        if (!g_running) {
            if (refused(g_auth.load(std::memory_order_relaxed))) {
                g_blocked = state::denied;
                set_state(state::denied);
                return;
            }
            start();
            return;
        }
        // Samples stopping without a disconnect: the sound moved to another device.
        const u64 last = g_last_sample_ns.load(std::memory_order_acquire), now = now_ns();
        const auto current = static_cast<state>(g_state.load(std::memory_order_relaxed));
        if (current == state::tracking && last && now > last && now - last > 500'000'000ull) {
            u32 expected = static_cast<u32>(state::tracking);
            if (g_state.compare_exchange_strong(expected, static_cast<u32>(state::waiting), std::memory_order_relaxed))
                spatial_renderer::publish_head(false, 0.0f, 0.0f, 0.0f);
        }
        // The listener may have refused access: no error comes. A change in System Settings only
        // reaches a running app when it restarts.
        if (current != state::waiting) return;
        const i32 auth = g_auth.load(std::memory_order_relaxed);
        if (!g_auth_settled) {
            if (refused(auth)) {
                stop(state::denied);
                g_blocked = state::denied;
                return;
            }
            if (auth == static_cast<i32>(CMAuthorizationStatusAuthorized)) g_auth_settled = true;
            else if (now - g_auth_asked_ns > 1'000'000'000ull) {
                g_auth_asked_ns = now;
                ask_authorization();
            }
        }
        if (!g_hinted && now - g_started_ns > 10'000'000'000ull) {
            g_hinted = true;
            std::printf(auth == static_cast<i32>(CMAuthorizationStatusAuthorized)
                            ? "\n[head] no head motion from these headphones yet (AirPods Pro, 3, 4 and Max, and "
                              "recent Beats, track the head)"
                            : "\n[head] macOS's Motion & Fitness request is unanswered: answer it, or allow Emusyne "
                              "in System Settings > Privacy & Security > Motion & Fitness and restart it");
            std::fflush(stdout);
        }
    }
}

void report()
{
    const auto now = static_cast<state>(g_state.load(std::memory_order_relaxed));
    if (now == g_reported) return;
    g_reported = now;
    if (g_streams > 0 && g_enabled) {
        std::printf("\n[head] %s", head_tracking::describe(now));
        std::fflush(stdout);
    }
}
}

namespace head_tracking {
void acquire()
{
    std::lock_guard lock(g_lock);
    g_streams++;
    reconcile();
}

void release()
{
    std::lock_guard lock(g_lock);
    if (g_streams) g_streams--;
    reconcile();
}

void set_enabled(bool on)
{
    std::lock_guard lock(g_lock);
    g_enabled = on;
    reconcile();
    report();
}

bool wanted()
{
    std::lock_guard lock(g_lock);
    return g_streams > 0 && g_enabled;
}

void recenter()
{
    if (status() == state::tracking) anchor_next(head_anchor::take::pose);
}

state status() { return static_cast<state>(g_state.load(std::memory_order_relaxed)); }
}
