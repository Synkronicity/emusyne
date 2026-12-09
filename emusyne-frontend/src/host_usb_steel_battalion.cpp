#include "host_usb_steel_battalion.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

#include "helpers/device_report_link.h"

#if EMUSYNE_LIBUSB
#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX // libusb.h brings in windows.h
#endif
#include <cstdarg>
#include <libusb.h>
#if defined(_WIN32) && defined(interface)
#undef interface // objbase.h's
#endif
#endif

// The controller as documented (xboxdevwiki.net/XID, "Steel Battalion"): VID 0A7Bh, PID D000h, no hub of its own,
// one configuration with one interface (class 58h, subclass 42h), interrupt endpoints 82h IN and 01h OUT, 32 bytes
// every 4 ms; XID descriptor type 80h subtype 01h, a 26-byte input report and a 22-byte output report (00h, 16h,
// then 4-bit lamp brightnesses). The emulated device (xbox_steel_battalion.cpp) gives the same.
namespace host_usb {
#if !EMUSYNE_LIBUSB
void steel_battalion_route(const std::vector<std::shared_ptr<device_report_link>> &) {}
void steel_battalion_raw_log(bool) {}
steel_battalion_status steel_battalion_status_now() { return {}; }
#else
namespace {
using clock = std::chrono::steady_clock;
constexpr u32 lamp_report_size = 22;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void log(const char *format, ...) {
    std::printf("\nSteel Battalion USB: ");
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::fflush(stdout);
}

const char *transfer_status_name(libusb_transfer_status status) {
    switch (status) {
    case LIBUSB_TRANSFER_COMPLETED: return "completed";
    case LIBUSB_TRANSFER_ERROR: return "transfer error";
    case LIBUSB_TRANSFER_TIMED_OUT: return "timed out";
    case LIBUSB_TRANSFER_CANCELLED: return "cancelled";
    case LIBUSB_TRANSFER_STALL: return "stalled";
    case LIBUSB_TRANSFER_NO_DEVICE: return "device gone";
    case LIBUSB_TRANSFER_OVERFLOW: return "overflow";
    }
    return "unknown";
}

// libusb's words for an error, and what the tester does about it on this host.
std::string error_text(const char *step, int error) {
    std::string text = std::string(step) + ": " + libusb_error_name(error) + " (" + libusb_strerror(error) + ")";
    switch (error) {
    case LIBUSB_ERROR_ACCESS:
#if defined(__linux__)
        text += "; no permission: install the udev rule (TESTING.md) and plug it in again";
#elif defined(_WIN32)
        text += "; another program has it open";
#else
        text += "; another program or driver has it";
#endif
        break;
    case LIBUSB_ERROR_NOT_SUPPORTED:
    case LIBUSB_ERROR_NOT_FOUND:
#if defined(_WIN32)
        text += "; no WinUSB driver on it: install one with Zadig (TESTING.md)";
#endif
        break;
    case LIBUSB_ERROR_BUSY: text += "; another program or driver has its interface"; break;
    default: break;
    }
    return text;
}

struct host;

struct real_device {
    host *owner{};
    libusb_device_handle *handle{};
    std::string where;
    u8 iface{}, in_endpoint{0x82}, out_endpoint{0x01};
    u16 in_size{32};
    bool has_out{true};
    libusb_transfer *in{}, *out{};
    std::array<u8, 64> in_buffer{};
    std::array<u8, LIBUSB_CONTROL_SETUP_SIZE + 64> out_buffer{};
    bool in_busy{}, out_busy{}, lost{}, stalled{};
    u32 failures_in_row{};
    std::shared_ptr<device_report_link> link;
    u64 lamp_seen{};
    std::vector<u8> last_report, last_logged, last_lamps_logged;
    bool first_report{true}, sent_lamps{};
    u64 reports{}, lamp_reports{}, errors{};
    u32 window{}, rate{};
    clock::time_point claimed_at{};
    bool rate_logged{};
};

// A device found that would not open or claim: tried again every few seconds, logged when its error changes.
struct failed_device {
    std::string where, detail;
    clock::time_point retry{};
    bool seen{};
};

struct host {
    std::mutex lock; // wanted, status
    std::condition_variable wake;
    std::vector<std::shared_ptr<device_report_link>> wanted;
    steel_battalion_status status;
    std::atomic<bool> raw{};
    std::atomic<bool> stopping{};
    std::thread worker;

    // The worker's own.
    libusb_context *context{};
    std::vector<std::unique_ptr<real_device>> devices;
    std::vector<failed_device> failed;
    std::string init_error;
    clock::time_point next_scan{}, next_second{}, next_status{};

    ~host() {
        if (!worker.joinable()) return;
        stopping = true;
        wake.notify_all();
        worker.join();
    }

    void start() {
        if (!worker.joinable()) worker = std::thread([this] { run(); });
    }

    void run();
    void scan();
    void open(libusb_device *device, const std::string &where);
    void route(const std::vector<std::shared_ptr<device_report_link>> &links);
    void send_lamps(real_device &d);
    void close(real_device &d, const char *why);
    void publish();
    void received(real_device &d, std::span<const u8> report);
};

std::string place(libusb_device *device) {
    std::array<u8, 8> ports{};
    const int depth = libusb_get_port_numbers(device, ports.data(), static_cast<int>(ports.size()));
    std::string where = "bus " + std::to_string(libusb_get_bus_number(device)) + ", port ";
    for (int n = 0; n < depth; ++n) where += (n ? "." : "") + std::to_string(ports[n]);
    if (depth <= 0) where += "?";
    return where;
}

void LIBUSB_CALL in_done(libusb_transfer *transfer) {
    auto &d = *static_cast<real_device *>(transfer->user_data);
    d.in_busy = false;
    switch (transfer->status) {
    case LIBUSB_TRANSFER_COMPLETED:
        d.failures_in_row = 0;
        if (transfer->actual_length > 0)
            d.owner->received(d, {transfer->buffer, static_cast<size_t>(transfer->actual_length)});
        break;
    case LIBUSB_TRANSFER_CANCELLED: return;
    case LIBUSB_TRANSFER_NO_DEVICE: d.lost = true; return;
    case LIBUSB_TRANSFER_STALL: d.stalled = true; return;
    default:
        ++d.errors;
        if (d.errors <= 5 || d.errors % 1000 == 0)
            log("%s: input report %s (%llu errors)", d.where.c_str(), transfer_status_name(transfer->status),
                static_cast<unsigned long long>(d.errors));
        if (++d.failures_in_row > 50) { d.lost = true; return; }
        break;
    }
    if (d.lost) return;
    if (const int error = libusb_submit_transfer(transfer); error == 0) d.in_busy = true;
    else if (error == LIBUSB_ERROR_NO_DEVICE) d.lost = true;
    else {
        log("%s: %s", d.where.c_str(), error_text("reading again", error).c_str());
        d.lost = true;
    }
}

void LIBUSB_CALL out_done(libusb_transfer *transfer) {
    auto &d = *static_cast<real_device *>(transfer->user_data);
    d.out_busy = false;
    if (transfer->status == LIBUSB_TRANSFER_COMPLETED) {
        ++d.lamp_reports;
    } else if (transfer->status == LIBUSB_TRANSFER_NO_DEVICE) {
        d.lost = true;
    } else if (transfer->status != LIBUSB_TRANSFER_CANCELLED) {
        ++d.errors;
        if (d.errors <= 5 || d.errors % 1000 == 0)
            log("%s: lamp report %s (%llu errors)", d.where.c_str(), transfer_status_name(transfer->status),
                static_cast<unsigned long long>(d.errors));
        d.lamp_seen = 0; // send the lamps again
    }
}

void host::received(real_device &d, std::span<const u8> report) {
    ++d.reports;
    ++d.window;
    if (d.link) d.link->post_input(report);
    if (d.first_report) {
        d.first_report = false;
        const std::string check = check_steel_battalion_report(report);
        if (check.empty())
            log("%s: first input report, as documented: %s", d.where.c_str(), hex_bytes(report).c_str());
        else
            log("%s: first input report, not as documented (%s): %s. Please send this log", d.where.c_str(),
                check.c_str(), hex_bytes(report).c_str());
    }
    if (raw && !std::equal(report.begin(), report.end(), d.last_logged.begin(), d.last_logged.end())) {
        d.last_logged.assign(report.begin(), report.end());
        log("%s: in  %s", d.where.c_str(), hex_bytes(report).c_str());
    }
    d.last_report.assign(report.begin(), report.end());
}

void host::open(libusb_device *device, const std::string &where) {
    auto fail = [&](std::string detail, libusb_device_handle *handle) {
        if (handle) libusb_close(handle);
        auto it = std::find_if(failed.begin(), failed.end(), [&](const failed_device &f) { return f.where == where; });
        if (it == failed.end()) it = failed.insert(failed.end(), failed_device{where, {}, {}, true});
        if (it->detail != detail) log("%s: %s", where.c_str(), detail.c_str());
        it->detail = std::move(detail);
        it->retry = clock::now() + std::chrono::seconds(3);
    };
    // Its descriptors are logged the first time; a retry logs only a new error.
    const bool first_try =
        std::none_of(failed.begin(), failed.end(), [&](const failed_device &f) { return f.where == where; });
    libusb_device_descriptor descriptor{};
    libusb_get_device_descriptor(device, &descriptor);
    libusb_device_handle *handle{};
    if (const int error = libusb_open(device, &handle); error) return fail(error_text("opening it", error), nullptr);
    // Linux's xpad driver takes interfaces of class 58h subclass 42h: libusb sets it aside while the interface
    // is claimed (where the system has such drivers).
    libusb_set_auto_detach_kernel_driver(handle, 1);
    int configuration = 0;
    if (libusb_get_configuration(handle, &configuration) == 0 && configuration == 0)
        if (const int error = libusb_set_configuration(handle, 1); error)
            return fail(error_text("configuring it", error), handle);
    auto d = std::make_unique<real_device>();
    d->owner = this;
    d->where = where;
    libusb_config_descriptor *config{};
    if (const int error = libusb_get_active_config_descriptor(device, &config); error)
        return fail(error_text("reading its configuration", error), handle);
    // Its XID interface (58h/42h), else the first; the first interrupt endpoint each way.
    const libusb_interface_descriptor *chosen{};
    for (u8 i = 0; i < config->bNumInterfaces && !chosen; ++i)
        for (int a = 0; a < config->interface[i].num_altsetting && !chosen; ++a) {
            const auto &alt = config->interface[i].altsetting[a];
            if (alt.bInterfaceClass == 0x58 && alt.bInterfaceSubClass == 0x42) chosen = &alt;
        }
    if (!chosen && config->bNumInterfaces && config->interface[0].num_altsetting)
        chosen = &config->interface[0].altsetting[0];
    if (!chosen) {
        libusb_free_config_descriptor(config);
        return fail("its configuration has no interface", handle);
    }
    bool has_in = false;
    d->has_out = false;
    std::string endpoints;
    for (u8 e = 0; e < chosen->bNumEndpoints; ++e) {
        const auto &ep = chosen->endpoint[e];
        char line[96];
        std::snprintf(line, sizeof line, "%s%02Xh %s, %u bytes, every %u ms", endpoints.empty() ? "" : "; ",
                      ep.bEndpointAddress, (ep.bmAttributes & 3) == 3 ? "interrupt" : "not interrupt",
                      ep.wMaxPacketSize, ep.bInterval);
        endpoints += line;
        if ((ep.bmAttributes & 3) != LIBUSB_TRANSFER_TYPE_INTERRUPT) continue;
        if ((ep.bEndpointAddress & 0x80) && !has_in) {
            has_in = true;
            d->in_endpoint = ep.bEndpointAddress;
            d->in_size = static_cast<u16>(std::clamp<u32>(ep.wMaxPacketSize, 1, d->in_buffer.size()));
        } else if (!(ep.bEndpointAddress & 0x80) && !d->has_out) {
            d->has_out = true;
            d->out_endpoint = ep.bEndpointAddress;
        }
    }
    d->iface = chosen->bInterfaceNumber;
    if (first_try) {
        log("%s: found %04X:%04X release %X.%02X; interface %u class %02Xh/%02Xh: %s", where.c_str(),
            descriptor.idVendor, descriptor.idProduct, descriptor.bcdDevice >> 8, descriptor.bcdDevice & 0xff,
            d->iface, chosen->bInterfaceClass, chosen->bInterfaceSubClass, endpoints.c_str());
        if (chosen->bInterfaceClass != 0x58 || chosen->bInterfaceSubClass != 0x42 || d->in_endpoint != 0x82 ||
            !d->has_out || d->out_endpoint != 0x01)
            log("%s: not as documented (class 58h/42h, IN 82h, OUT 01h): using what it has. Please send this log",
                where.c_str());
    }
    libusb_free_config_descriptor(config);
    if (!has_in) return fail("it has no interrupt IN endpoint", handle);
    if (const int error = libusb_claim_interface(handle, d->iface); error)
        return fail(error_text("claiming its interface", error), handle);
    // Its XID descriptor, for the log (the type, subtype and report sizes).
    std::array<u8, 16> xid{};
    const int got = libusb_control_transfer(handle, 0xc1, 0x06, 0x4200, d->iface, xid.data(), xid.size(), 500);
    if (got < 0) log("%s: %s", where.c_str(), error_text("reading its XID descriptor", got).c_str());
    else {
        const bool documented = got >= 8 && xid[1] == 0x42 && xid[4] == 0x80 && xid[5] == 0x01 && xid[6] == 26 &&
                                xid[7] == 22;
        log("%s: XID descriptor %s%s", where.c_str(), hex_bytes({xid.data(), static_cast<size_t>(got)}).c_str(),
            documented ? " (type 80h, subtype 01h, 26-byte input, 22-byte output: as documented)"
                       : " (not as documented: type 80h, subtype 01h, 26 and 22 bytes expected)");
    }
    // Where its controls are now (XID's GET_REPORT): it may report only when one changes.
    std::array<u8, 32> now{};
    const int size = libusb_control_transfer(handle, 0xa1, 0x01, 0x0100, d->iface, now.data(), 26, 500);
    if (size > 0) received(*d, {now.data(), static_cast<size_t>(size)});
    else if (size < 0) log("%s: %s", where.c_str(), error_text("asking for its controls (GET_REPORT)", size).c_str());
    d->handle = handle;
    d->in = libusb_alloc_transfer(0);
    d->out = libusb_alloc_transfer(0);
    libusb_fill_interrupt_transfer(d->in, handle, d->in_endpoint, d->in_buffer.data(), d->in_size, in_done, d.get(), 0);
    if (const int error = libusb_submit_transfer(d->in); error) {
        libusb_free_transfer(d->in);
        libusb_free_transfer(d->out);
        libusb_release_interface(handle, d->iface);
        d->handle = nullptr;
        return fail(error_text("reading it", error), handle);
    }
    d->in_busy = true;
    d->claimed_at = clock::now();
    std::erase_if(failed, [&](const failed_device &f) { return f.where == where; });
    char lamps_to[32];
    if (d->has_out) std::snprintf(lamps_to, sizeof lamps_to, "endpoint %02Xh", d->out_endpoint);
    else std::snprintf(lamps_to, sizeof lamps_to, "SET_REPORT");
    log("%s: claimed; input reports from endpoint %02Xh, lamps to %s", where.c_str(), d->in_endpoint, lamps_to);
    devices.push_back(std::move(d));
}

void host::scan() {
    libusb_device **list{};
    const ssize_t count = libusb_get_device_list(context, &list);
    if (count < 0) {
        const std::string text = error_text("listing USB devices", static_cast<int>(count));
        if (init_error != text) log("%s", text.c_str());
        init_error = text;
        return;
    }
    init_error.clear();
    for (auto &f : failed) f.seen = false;
    const auto now = clock::now();
    for (ssize_t n = 0; n < count; ++n) {
        libusb_device_descriptor descriptor{};
        if (libusb_get_device_descriptor(list[n], &descriptor) != 0) continue;
        if (descriptor.idVendor != steel_battalion_vendor || descriptor.idProduct != steel_battalion_product) continue;
        const std::string where = place(list[n]);
        if (std::any_of(devices.begin(), devices.end(), [&](const auto &d) { return d->where == where; })) continue;
        auto it = std::find_if(failed.begin(), failed.end(), [&](const failed_device &f) { return f.where == where; });
        if (it != failed.end()) {
            it->seen = true;
            if (now < it->retry) continue;
        }
        open(list[n], where);
    }
    // One no longer there is forgotten (its error goes with it).
    std::erase_if(failed, [](const failed_device &f) { return !f.seen; });
    libusb_free_device_list(list, 1);
}

void host::send_lamps(real_device &d) {
    if (!d.link || d.out_busy || d.lost || !d.out) return;
    std::array<u8, 64> lamps{};
    const u32 size = d.link->take_output(lamps, d.lamp_seen);
    if (!size) return;
    if (raw &&
        !std::equal(lamps.begin(), lamps.begin() + size, d.last_lamps_logged.begin(), d.last_lamps_logged.end())) {
        d.last_lamps_logged.assign(lamps.begin(), lamps.begin() + size);
        log("%s: out %s", d.where.c_str(), hex_bytes({lamps.data(), size}).c_str());
    }
    if (d.has_out) {
        std::copy_n(lamps.begin(), size, d.out_buffer.begin());
        libusb_fill_interrupt_transfer(d.out, d.handle, d.out_endpoint, d.out_buffer.data(), static_cast<int>(size),
                                       out_done, &d, 1000);
    } else {
        // No OUT endpoint: XID's SET_REPORT to the interface.
        libusb_fill_control_setup(d.out_buffer.data(), 0x21, 0x09, 0x0200, d.iface, static_cast<u16>(size));
        std::copy_n(lamps.begin(), size, d.out_buffer.begin() + LIBUSB_CONTROL_SETUP_SIZE);
        libusb_fill_control_transfer(d.out, d.handle, d.out_buffer.data(), out_done, &d, 1000);
    }
    if (const int error = libusb_submit_transfer(d.out); error == 0) {
        d.out_busy = true;
        d.sent_lamps = true;
    } else if (error == LIBUSB_ERROR_NO_DEVICE) {
        d.lost = true;
    } else {
        ++d.errors;
        if (d.errors <= 5) log("%s: %s", d.where.c_str(), error_text("sending lamps", error).c_str());
    }
}

// Lets go of a real controller: its link goes back to the emulated controls, its lamps dark when it is still here.
void host::close(real_device &d, const char *why) {
    if (d.link) d.link->set_live(false);
    if (d.in_busy) libusb_cancel_transfer(d.in);
    if (d.out_busy) libusb_cancel_transfer(d.out);
    for (u32 n = 0; n < 100 && (d.in_busy || d.out_busy); ++n) {
        struct timeval wait{0, 10000};
        libusb_handle_events_timeout_completed(context, &wait, nullptr);
    }
    if (!d.lost && d.sent_lamps) {
        std::array<u8, lamp_report_size> dark{0, lamp_report_size};
        int sent = 0;
        if (d.has_out) libusb_interrupt_transfer(d.handle, d.out_endpoint, dark.data(), dark.size(), &sent, 200);
        else libusb_control_transfer(d.handle, 0x21, 0x09, 0x0200, d.iface, dark.data(), dark.size(), 200);
    }
    if (!d.in_busy && !d.out_busy) {
        libusb_free_transfer(d.in);
        libusb_free_transfer(d.out);
    } // else a transfer libusb still holds: leaked rather than freed under it
    libusb_release_interface(d.handle, d.iface);
    libusb_close(d.handle);
    log("%s: released (%s) after %llu input reports, %llu lamp reports, %llu errors", d.where.c_str(), why,
        static_cast<unsigned long long>(d.reports), static_cast<unsigned long long>(d.lamp_reports),
        static_cast<unsigned long long>(d.errors));
    d.handle = nullptr;
}

// The links wanted, to the real controllers in the order found.
void host::route(const std::vector<std::shared_ptr<device_report_link>> &links) {
    for (size_t n = 0; n < devices.size(); ++n) {
        real_device &d = *devices[n];
        const std::shared_ptr<device_report_link> link = n < links.size() ? links[n] : nullptr;
        if (d.link == link) continue;
        if (d.link) d.link->set_live(false);
        d.link = link;
        d.lamp_seen = 0; // the game's lamps as they are now
        if (link) {
            if (!d.last_report.empty()) link->post_input(d.last_report);
            link->set_live(true);
            log("%s: feeding emulated controller %zu (in port order)", d.where.c_str(), n + 1);
        } else {
            log("%s: feeding no emulated controller", d.where.c_str());
        }
    }
}

void host::publish() {
    std::lock_guard guard{lock};
    status.built = true;
    status.searching = !wanted.empty();
    status.error = init_error;
    status.devices.clear();
    for (const auto &d : devices) {
        steel_battalion_device &s = status.devices.emplace_back();
        s.now = steel_battalion_device::state::claimed;
        s.where = d->where;
        s.feeds = d->link.get();
        s.reports_per_second = d->rate;
        s.reports = d->reports;
        s.lamp_reports = d->lamp_reports;
        s.errors = d->errors;
        s.last_report = d->last_report;
    }
    for (const auto &f : failed) {
        steel_battalion_device &s = status.devices.emplace_back();
        s.now = steel_battalion_device::state::failed;
        s.where = f.where;
        s.detail = f.detail;
    }
}

void host::run() {
    while (!stopping) {
        std::vector<std::shared_ptr<device_report_link>> links;
        {
            std::unique_lock guard{lock};
            links = wanted;
        }
        if (links.empty()) {
            for (auto &d : devices) close(*d, "no emulated controller wants it");
            devices.clear();
            failed.clear();
            publish();
            std::unique_lock guard{lock};
            wake.wait_for(guard, std::chrono::seconds(1), [&] { return stopping || !wanted.empty(); });
            continue;
        }
        if (!context) {
            if (const int error = libusb_init(&context); error) {
                context = nullptr;
                const std::string text = error_text("starting libusb", error);
                if (init_error != text) log("%s", text.c_str());
                init_error = text;
                publish();
                std::unique_lock guard{lock};
                wake.wait_for(guard, std::chrono::seconds(2), [&] { return stopping.load(); });
                continue;
            }
            const libusb_version *version = libusb_get_version();
            log("libusb %u.%u.%u started; looking for %04X:%04X", version->major, version->minor, version->micro,
                steel_battalion_vendor, steel_battalion_product);
        }
        const auto now = clock::now();
        if (now >= next_scan) {
            scan();
            next_scan = now + std::chrono::seconds(1);
        }
        route(links);
        for (auto &d : devices) {
            if (d->stalled && !d->lost) {
                d->stalled = false;
                libusb_clear_halt(d->handle, d->in_endpoint);
                if (libusb_submit_transfer(d->in) == 0) d->in_busy = true;
                else d->lost = true;
            }
            send_lamps(*d);
        }
        if (!devices.empty()) {
            struct timeval wait{0, 5000};
            libusb_handle_events_timeout_completed(context, &wait, nullptr);
        } else {
            std::unique_lock guard{lock};
            wake.wait_for(guard, std::chrono::milliseconds(250), [&] { return stopping.load(); });
        }
        for (auto &d : devices)
            if (d->lost) close(*d, "unplugged or stopped answering");
        if (std::erase_if(devices, [](const auto &d) { return d->handle == nullptr; })) route(links);
        if (clock::now() >= next_second) {
            next_second = clock::now() + std::chrono::seconds(1);
            for (auto &d : devices) {
                d->rate = d->window;
                d->window = 0;
                if (!d->rate_logged && clock::now() - d->claimed_at >= std::chrono::seconds(5)) {
                    d->rate_logged = true;
                    log("%s: %u input reports a second (a report when a control changes is normal: 0 at rest)",
                        d->where.c_str(), d->rate);
                }
            }
        }
        if (clock::now() >= next_status) {
            next_status = clock::now() + std::chrono::milliseconds(250);
            publish();
        }
    }
    for (auto &d : devices) close(*d, "closing");
    devices.clear();
    if (context) libusb_exit(context);
    context = nullptr;
}

host &the_host() {
    static host h;
    return h;
}
}

void steel_battalion_route(const std::vector<std::shared_ptr<device_report_link>> &links) {
    host &h = the_host();
    {
        std::lock_guard guard{h.lock};
        if (h.wanted == links) return;
        h.wanted = links;
    }
    if (!links.empty()) h.start();
    h.wake.notify_all();
}

void steel_battalion_raw_log(bool on) {
    host &h = the_host();
    if (h.raw.exchange(on) != on) log("raw report logging %s", on ? "on" : "off");
}

steel_battalion_status steel_battalion_status_now() {
    host &h = the_host();
    std::lock_guard guard{h.lock};
    steel_battalion_status s = h.status;
    s.built = true;
    s.searching = !h.wanted.empty();
    return s;
}
#endif
}
