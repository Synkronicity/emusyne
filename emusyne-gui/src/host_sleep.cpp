// The host's sleep and wake, from the OS (host_profile.h: watch_host_sleep).
//   macOS: IOKit's system power notifications, on a dispatch queue; the sleep waits for our acknowledgment.
//   Windows: the suspend/resume notification callback (RegisterSuspendResumeNotification).
//   Linux (the Steam Deck too): logind's PrepareForSleep signal, through libsystemd's sd-bus (loaded at run
//   time), holding a delay inhibitor so the sleep waits until we are ready.
//   Elsewhere (Android: its lifecycle events), nothing.
#include "host_profile.h"

#include <atomic>
#include <chrono>
#include <thread>

#if defined(__APPLE__)
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {
std::atomic<bool> asleep{false};
std::atomic<u32> sleeps{0};
void (*prepare_fn)(void *){};
void *prepare_opaque{};
bool watching{};

// The OS's notice before the host sleeps: on the notification's own thread.
void will_sleep()
{
    sleeps.fetch_add(1);
    asleep.store(true);
    if (prepare_fn) prepare_fn(prepare_opaque);
}

void did_wake() { asleep.store(false); }

#if defined(__APPLE__)
io_connect_t root_port{};

void power_message(void *, io_service_t, natural_t type, void *argument)
{
    switch (type) {
    case kIOMessageCanSystemSleep: // idle sleep, asked first: allowed
        IOAllowPowerChange(root_port, reinterpret_cast<long>(argument));
        break;
    case kIOMessageSystemWillSleep: // it sleeps once every client allows it (or after 30 s)
        will_sleep();
        IOAllowPowerChange(root_port, reinterpret_cast<long>(argument));
        break;
    case kIOMessageSystemWillNotSleep:
    case kIOMessageSystemHasPoweredOn: did_wake(); break;
    default: break;
    }
}

bool start_watching()
{
    IONotificationPortRef port{};
    io_object_t notifier{};
    root_port = IORegisterForSystemPower(nullptr, &port, power_message, &notifier);
    if (!root_port) return false;
    IONotificationPortSetDispatchQueue(port, dispatch_queue_create("emusyne.host-sleep", DISPATCH_QUEUE_SERIAL));
    return true;
}
#elif defined(_WIN32)
ULONG CALLBACK power_message(PVOID, ULONG type, PVOID)
{
    switch (type) {
    case PBT_APMSUSPEND: will_sleep(); break;
    case PBT_APMRESUMEAUTOMATIC:
    case PBT_APMRESUMESUSPEND: did_wake(); break;
    default: break;
    }
    return 0;
}

bool start_watching()
{
    // DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS and DEVICE_NOTIFY_CALLBACK (2), Windows 8 on; MinGW's headers lack them.
    struct subscribe_parameters {
        ULONG(CALLBACK *callback)(PVOID context, ULONG type, PVOID setting);
        PVOID context;
    };
    static subscribe_parameters params{power_message, nullptr};
    constexpr DWORD notify_callback = 2;
    return RegisterSuspendResumeNotification(&params, notify_callback) != nullptr;
}
#elif defined(__linux__) && !defined(__ANDROID__)
// sd-bus, by its C API (libsystemd.so.0): opaque handles, the calls this file makes.
struct sd_bus;
struct sd_bus_message;
struct sd_bus_slot;
struct sd_bus_error {
    const char *name, *message;
    int need_free;
};
using sd_bus_message_handler_t = int (*)(sd_bus_message *, void *, sd_bus_error *);
struct sd_bus_api {
    int (*open_system)(sd_bus **);
    int (*match_signal)(sd_bus *, sd_bus_slot **, const char *, const char *, const char *, const char *,
                        sd_bus_message_handler_t, void *);
    int (*process)(sd_bus *, sd_bus_message **);
    int (*wait)(sd_bus *, unsigned long long);
    int (*call_method)(sd_bus *, const char *, const char *, const char *, const char *, sd_bus_error *,
                       sd_bus_message **, const char *, ...);
    int (*message_read)(sd_bus_message *, const char *, ...);
    sd_bus_message *(*message_unref)(sd_bus_message *);
    void (*error_free)(sd_bus_error *);
} bus_api;
sd_bus *bus{};
int delay_lock = -1; // logind waits for this descriptor's close (up to its InhibitDelayMaxSec) before sleeping

constexpr const char *login1 = "org.freedesktop.login1", *login1_path = "/org/freedesktop/login1",
                     *login1_manager = "org.freedesktop.login1.Manager";

void take_delay_lock()
{
    if (delay_lock >= 0) return;
    sd_bus_error error{};
    sd_bus_message *reply{};
    if (bus_api.call_method(bus, login1, login1_path, login1_manager, "Inhibit", &error, &reply, "ssss", "sleep",
                            "Emusyne", "Pausing the emulated machine", "delay") >= 0) {
        int fd = -1;
        if (bus_api.message_read(reply, "h", &fd) >= 0 && fd >= 0) delay_lock = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    }
    if (reply) bus_api.message_unref(reply);
    bus_api.error_free(&error);
}

int prepare_for_sleep(sd_bus_message *message, void *, sd_bus_error *)
{
    int start = 0;
    if (bus_api.message_read(message, "b", &start) < 0) return 0;
    if (start) {
        will_sleep();
        if (delay_lock >= 0) close(delay_lock);
        delay_lock = -1;
    } else {
        did_wake();
        take_delay_lock();
    }
    return 0;
}

template <typename F> bool load(void *lib, F &fn, const char *name)
{
    fn = reinterpret_cast<F>(dlsym(lib, name));
    return fn != nullptr;
}

bool start_watching()
{
    void *lib = dlopen("libsystemd.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return false;
    if (!load(lib, bus_api.open_system, "sd_bus_open_system") || !load(lib, bus_api.match_signal, "sd_bus_match_signal") ||
        !load(lib, bus_api.process, "sd_bus_process") || !load(lib, bus_api.wait, "sd_bus_wait") ||
        !load(lib, bus_api.call_method, "sd_bus_call_method") || !load(lib, bus_api.message_read, "sd_bus_message_read") ||
        !load(lib, bus_api.message_unref, "sd_bus_message_unref") || !load(lib, bus_api.error_free, "sd_bus_error_free"))
        return false;
    if (bus_api.open_system(&bus) < 0) return false;
    if (bus_api.match_signal(bus, nullptr, login1, login1_path, login1_manager, "PrepareForSleep", prepare_for_sleep,
                             nullptr) < 0)
        return false;
    take_delay_lock();
    // The bus is this thread's alone from here on.
    std::thread([] {
        for (;;) {
            int r;
            while ((r = bus_api.process(bus, nullptr)) > 0) {}
            if (r < 0 || bus_api.wait(bus, ~0ull) < 0) return; // the bus is gone: no more notices
        }
    }).detach();
    return true;
}
#else
bool start_watching() { return false; }
#endif
} // namespace

bool watch_host_sleep(void (*prepare)(void *), void *opaque)
{
    if (watching) return true;
    prepare_fn = prepare;
    prepare_opaque = opaque;
    watching = start_watching();
    return watching;
}

bool host_asleep() { return asleep.load(); }

u32 host_sleeps() { return sleeps.load(); }

void stand_in_host_sleep(double seconds)
{
    std::thread([seconds] {
        will_sleep();
        std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
        did_wake();
    }).detach();
}
