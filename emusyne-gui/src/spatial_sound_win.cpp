#include "spatial_sound_win.h"
#include "host_profile.h"

#if defined(_WIN32)
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <spatialaudioclient.h>
#include <shellapi.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
template<typename T> struct com_ptr {
    T *p{};
    com_ptr() = default;
    com_ptr(const com_ptr &) = delete;
    com_ptr &operator=(const com_ptr &) = delete;
    ~com_ptr() { reset(); }
    void reset() {
        if (p) {
            p->Release();
            p = nullptr;
        }
    }
    void **put() {
        reset();
        return reinterpret_cast<void **>(&p);
    }
    T **put_typed() {
        reset();
        return &p;
    }
    T *operator->() const { return p; }
    T *get() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

struct handle_guard {
    HANDLE h{};
    ~handle_guard() {
        if (h) CloseHandle(h);
    }
};

// PKEY_AudioEndpoint_FormFactor: an EndpointFormFactor.
const PROPERTYKEY form_factor_key{{0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}}, 0};

constexpr GUID kSubTypeIeeeFloat{
    0x00000003u, 0x0000u, 0x0010u, {0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u}
};

bool is_mono_ieee_float(const WAVEFORMATEX *wfx) noexcept {
    if (!wfx || wfx->nChannels != 1 || wfx->wBitsPerSample != 32) return false;
    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        wfx->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wfx);
        return std::memcmp(&ext->SubFormat, &kSubTypeIeeeFloat, sizeof(GUID)) == 0;
    }
    return false;
}

bool is_spatial_invalidated(HRESULT hr) noexcept {
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED) return true;
#ifdef AUDCLNT_E_RESOURCES_INVALIDATED
    if (hr == AUDCLNT_E_RESOURCES_INVALIDATED) return true;
#endif
#ifdef SPTLAUDCLNT_E_RESOURCES_INVALIDATED
    if (hr == SPTLAUDCLNT_E_RESOURCES_INVALIDATED) return true;
#endif
#ifdef SPTLAUDCLNT_E_DESTROYED
    if (hr == SPTLAUDCLNT_E_DESTROYED) return true;
#endif
    return false;
}

// Windows calls an endpoint notifier on a thread of its own and wants it quick: it only sets flags and counts.
// A spatial sink's stops it for the default render endpoint changing (invalidated, stop_event); the output's
// watch counts every change to the render endpoints (generation).
class endpoint_notifier final : public IMMNotificationClient {
public:
    endpoint_notifier(std::atomic<bool> *invalidated_flag, HANDLE stop_ev, std::atomic<u32> *generation) noexcept
        : invalidated_(invalidated_flag), stop_event_(stop_ev), generation_(generation) {}

    // The default render endpoint (eConsole, the one the probe reads): its own properties count.
    void set_default_render(LPCWSTR id) {
        std::lock_guard<std::mutex> hold(default_lock_);
        default_render_ = id ? id : L"";
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualGUID(riid, __uuidof(IUnknown)) || IsEqualGUID(riid, __uuidof(IMMNotificationClient))) {
            *ppv = static_cast<IMMNotificationClient *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        count();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        count();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        count();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR id) override {
        if (flow != eRender) return S_OK;
        if (role == eConsole) {
            if (invalidated_) invalidated_->store(true, std::memory_order_release);
            if (stop_event_) SetEvent(stop_event_);
            if (generation_) set_default_render(id);
        }
        if (role == eConsole || role == eMultimedia) count();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR id, const PROPERTYKEY) override {
        if (!generation_ || !id) return S_OK;
        bool is_default;
        {
            std::lock_guard<std::mutex> hold(default_lock_);
            is_default = default_render_ == id;
        }
        if (is_default) count();
        return S_OK;
    }

private:
    void count() noexcept {
        if (generation_) generation_->fetch_add(1, std::memory_order_release);
    }

    std::atomic<LONG> ref_{1};
    std::atomic<bool> *invalidated_{};
    HANDLE stop_event_{};
    std::atomic<u32> *generation_{};
    std::mutex default_lock_;
    std::wstring default_render_;
};

std::atomic<u32> g_output_generation{0};

// The output's watch: a thread of its own holds the registration in its own COM apartment, whatever the caller's.
struct output_watch {
    std::mutex lock;
    std::thread worker;
    HANDLE stop_event{};
};

output_watch &the_output_watch() {
    static auto *watch = new output_watch; // never destroyed: exit may find it running
    return *watch;
}

void output_watch_main(HANDLE stop_event) noexcept {
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com_hr) && com_hr != RPC_E_CHANGED_MODE) return;
    {
        com_ptr<IMMDeviceEnumerator> devices;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                       __uuidof(IMMDeviceEnumerator), devices.put()))) {
            endpoint_notifier *notifier = new endpoint_notifier(nullptr, nullptr, &g_output_generation);
            {
                com_ptr<IMMDevice> device;
                LPWSTR id = nullptr;
                if (SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, device.put_typed())) &&
                    SUCCEEDED(device->GetId(&id)) && id) {
                    notifier->set_default_render(id);
                    CoTaskMemFree(id);
                }
            }
            if (SUCCEEDED(devices->RegisterEndpointNotificationCallback(notifier))) {
                WaitForSingleObject(stop_event, INFINITE);
                devices->UnregisterEndpointNotificationCallback(notifier);
            }
            notifier->Release();
        }
    }
    if (SUCCEEDED(com_hr)) CoUninitialize();
}
} // namespace

struct windows_spatial_sink::impl {
    std::thread worker{};
    HANDLE ready_event{};
    HANDLE go_event{};
    HANDLE stop_event{};
    std::atomic<bool> open_ok{false};
    std::atomic<bool> running{false};
    std::atomic<bool> invalidated{false};
    std::atomic<bool> failed{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<u32> rate{48000};
    mix_callback_fn cb{};
    void *user_data{};

    void close_events() noexcept {
        if (ready_event) { CloseHandle(ready_event); ready_event = nullptr; }
        if (go_event) { CloseHandle(go_event); go_event = nullptr; }
        if (stop_event) { CloseHandle(stop_event); stop_event = nullptr; }
    }
    ~impl() { close_events(); }

    void thread_main(u32 preferred_rate) noexcept {
        using av_set_fn = HANDLE(WINAPI *)(LPCWSTR, LPDWORD);
        using av_revert_fn = BOOL(WINAPI *)(HANDLE);

        HMODULE avrt_mod = LoadLibraryW(L"avrt.dll");
        HANDLE mmcss_handle = nullptr;
        av_revert_fn av_revert = nullptr;
        if (avrt_mod) {
            auto av_set = reinterpret_cast<av_set_fn>(
                reinterpret_cast<void *>(GetProcAddress(avrt_mod, "AvSetMmThreadCharacteristicsW")));
            av_revert = reinterpret_cast<av_revert_fn>(
                reinterpret_cast<void *>(GetProcAddress(avrt_mod, "AvRevertMmThreadCharacteristics")));
            if (av_set) {
                DWORD task_index = 0;
                mmcss_handle = av_set(L"Pro Audio", &task_index);
            }
        }
        struct mmcss_guard {
            HANDLE &handle;
            av_revert_fn &revert;
            HMODULE &mod;
            ~mmcss_guard() {
                if (handle && revert) revert(handle);
                if (mod) FreeLibrary(mod);
            }
        } mmcss_cleanup{mmcss_handle, av_revert, avrt_mod};

        struct ready_guard {
            HANDLE ev;
            bool done{false};
            void signal() noexcept {
                if (!done && ev) {
                    done = true;
                    SetEvent(ev);
                }
            }
            ~ready_guard() { signal(); }
        } ready_signal{ready_event};

        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(com_hr) && com_hr != RPC_E_CHANGED_MODE) {
            return;
        }

        {
            com_ptr<IMMDeviceEnumerator> devices;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                        __uuidof(IMMDeviceEnumerator), devices.put()))) {
                return;
            }

            endpoint_notifier *notifier = new endpoint_notifier(&invalidated, stop_event, nullptr);
            const bool registered = SUCCEEDED(devices->RegisterEndpointNotificationCallback(notifier));
            struct notifier_guard {
                IMMDeviceEnumerator *enum_ptr;
                endpoint_notifier *cli;
                bool reg;
                ~notifier_guard() {
                    if (reg && enum_ptr && cli) enum_ptr->UnregisterEndpointNotificationCallback(cli);
                    if (cli) cli->Release();
                }
            } notifier_cleanup{devices.get(), notifier, registered};

            com_ptr<IMMDevice> device;
            if (FAILED(devices->GetDefaultAudioEndpoint(eRender, eConsole, device.put_typed())) || !device) {
                return;
            }

            com_ptr<ISpatialAudioClient> spatial;
            if (FAILED(device->Activate(__uuidof(ISpatialAudioClient), CLSCTX_INPROC_SERVER, nullptr, spatial.put())) ||
                !spatial) {
                return;
            }
            if (spatial->IsSpatialAudioStreamAvailable(__uuidof(ISpatialAudioObjectRenderStream), nullptr) != S_OK) {
                return;
            }

            com_ptr<IAudioFormatEnumerator> fmt_enum;
            if (FAILED(spatial->GetSupportedAudioObjectFormatEnumerator(fmt_enum.put_typed())) || !fmt_enum) {
                return;
            }
            UINT32 fmt_count = 0;
            if (FAILED(fmt_enum->GetCount(&fmt_count)) || fmt_count == 0) {
                return;
            }

            WAVEFORMATEX *selected_fmt = nullptr;
            WAVEFORMATEX *first_float = nullptr;
            WAVEFORMATEX *first_any = nullptr;
            for (UINT32 i = 0; i < fmt_count; ++i) {
                WAVEFORMATEX *fmt = nullptr;
                if (FAILED(fmt_enum->GetFormat(i, &fmt)) || !fmt) continue;
                if (!first_any) first_any = fmt;
                if (is_mono_ieee_float(fmt)) {
                    if (!first_float) first_float = fmt;
                    if (fmt->nSamplesPerSec == preferred_rate) {
                        selected_fmt = fmt;
                        break;
                    }
                }
            }
            if (!selected_fmt) selected_fmt = first_float ? first_float : first_any;
            if (!selected_fmt || !is_mono_ieee_float(selected_fmt)) {
                return;
            }

            handle_guard buffer_event{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
            if (!buffer_event.h) {
                return;
            }

            SpatialAudioObjectRenderStreamActivationParams activation{};
            activation.ObjectFormat = selected_fmt;
            activation.StaticObjectTypeMask = static_cast<AudioObjectType>(
                static_cast<UINT32>(AudioObjectType_FrontLeft) |
                static_cast<UINT32>(AudioObjectType_FrontRight) |
                static_cast<UINT32>(AudioObjectType_FrontCenter) |
                static_cast<UINT32>(AudioObjectType_LowFrequency) |
                static_cast<UINT32>(AudioObjectType_BackLeft) |
                static_cast<UINT32>(AudioObjectType_BackRight));
            activation.MinDynamicObjectCount = 0;
            activation.MaxDynamicObjectCount = 0;
            activation.Category = AudioCategory_GameEffects;
            activation.EventHandle = buffer_event.h;
            activation.NotifyObject = nullptr;

            PROPVARIANT pv;
            PropVariantInit(&pv);
            pv.vt = VT_BLOB;
            pv.blob.cbSize = sizeof(activation);
            pv.blob.pBlobData = reinterpret_cast<BYTE *>(&activation);

            com_ptr<ISpatialAudioObjectRenderStream> stream;
            if (FAILED(spatial->ActivateSpatialAudioStream(&pv, __uuidof(ISpatialAudioObjectRenderStream),
                                                           stream.put())) || !stream) {
                return;
            }

            rate.store(selected_fmt->nSamplesPerSec, std::memory_order_release);
            open_ok.store(true, std::memory_order_release);
            ready_signal.signal();

            HANDLE start_handles[2]{stop_event, go_event};
            const DWORD wait_go = WaitForMultipleObjects(2, start_handles, FALSE, INFINITE);
            if (wait_go != WAIT_OBJECT_0 + 1 || stop_requested.load(std::memory_order_acquire)) {
                running.store(false, std::memory_order_release);
                return;
            }

            if (FAILED(stream->Start())) {
                failed.store(true, std::memory_order_release);
                running.store(false, std::memory_order_release);
                return;
            }

            // Emusyne AC-3 order [0..5]: FL, FC, FR, BL, BR, LFE.
            static constexpr std::array<AudioObjectType, 6> kBedTypes{
                AudioObjectType_FrontLeft,
                AudioObjectType_FrontCenter,
                AudioObjectType_FrontRight,
                AudioObjectType_BackLeft,
                AudioObjectType_BackRight,
                AudioObjectType_LowFrequency
            };

            std::array<com_ptr<ISpatialAudioObject>, 6> objects;
            std::vector<f32> scratch;
            HANDLE loop_handles[2]{stop_event, buffer_event.h};

            while (!stop_requested.load(std::memory_order_acquire) &&
                   !invalidated.load(std::memory_order_acquire)) {
                const DWORD w = WaitForMultipleObjects(2, loop_handles, FALSE, 100);
                if (w == WAIT_OBJECT_0 || stop_requested.load(std::memory_order_acquire)) break;
                if (w == WAIT_TIMEOUT) continue;
                if (w != WAIT_OBJECT_0 + 1) break;

                UINT32 avail_dyn = 0;
                UINT32 frame_count = 0;
                const HRESULT begin_hr = stream->BeginUpdatingAudioObjects(&avail_dyn, &frame_count);
                if (is_spatial_invalidated(begin_hr)) {
                    invalidated.store(true, std::memory_order_release);
                    break;
                }
                if (FAILED(begin_hr)) break;

                bool bed_ok = true;
                for (size_t c = 0; c < 6; ++c) {
                    if (!objects[c]) {
                        const HRESULT act_hr = stream->ActivateSpatialAudioObject(kBedTypes[c], objects[c].put_typed());
                        if (is_spatial_invalidated(act_hr)) {
                            invalidated.store(true, std::memory_order_release);
                            bed_ok = false;
                            break;
                        }
                        if (FAILED(act_hr) || !objects[c]) {
                            bed_ok = false;
                            break;
                        }
                    }
                }

                if (bed_ok && frame_count > 0 && cb) {
                    const size_t needed = static_cast<size_t>(frame_count) * 6;
                    if (scratch.size() < needed) scratch.resize(needed);
                    std::memset(scratch.data(), 0, needed * sizeof(f32));
                    cb(user_data, scratch.data(), frame_count, rate.load(std::memory_order_relaxed));

                    for (size_t c = 0; c < 6; ++c) {
                        BYTE *bytes = nullptr;
                        UINT32 byte_len = 0;
                        const HRESULT buf_hr = objects[c]->GetBuffer(&bytes, &byte_len);
                        if (is_spatial_invalidated(buf_hr)) {
                            invalidated.store(true, std::memory_order_release);
                            bed_ok = false;
                            break;
                        }
                        if (SUCCEEDED(buf_hr) && bytes && byte_len > 0) {
                            const u32 cap_frames = byte_len / static_cast<u32>(sizeof(f32));
                            const u32 copy_frames = std::min<u32>(frame_count, cap_frames);
                            auto *dst = reinterpret_cast<f32 *>(bytes);
                            for (u32 f = 0; f < copy_frames; ++f)
                                dst[f] = scratch[static_cast<size_t>(f) * 6 + c];
                            const size_t copied_bytes = static_cast<size_t>(copy_frames) * sizeof(f32);
                            if (byte_len > copied_bytes)
                                std::memset(bytes + copied_bytes, 0, byte_len - copied_bytes);
                        }
                    }
                }

                const HRESULT end_hr = stream->EndUpdatingAudioObjects();
                if (is_spatial_invalidated(end_hr)) {
                    invalidated.store(true, std::memory_order_release);
                    break;
                }
                if (FAILED(end_hr) || !bed_ok) break;
            }

            // Every way out but stop() and a lost device is a failure the owner reopens from (backend_invalidated).
            if (!stop_requested.load(std::memory_order_acquire) && !invalidated.load(std::memory_order_acquire))
                failed.store(true, std::memory_order_release);
            for (auto &obj : objects) obj.reset();
            stream->Stop();
            running.store(false, std::memory_order_release);
        }

        if (SUCCEEDED(com_hr)) CoUninitialize();
    }
};

windows_spatial_sink::windows_spatial_sink() : p(std::make_shared<impl>()) {}

windows_spatial_sink::~windows_spatial_sink() {
    stop();
}

bool windows_spatial_sink::open(u32 preferred_rate) {
    if (!p) return false;
    stop();
    p->invalidated.store(false, std::memory_order_relaxed);
    p->failed.store(false, std::memory_order_relaxed);
    p->stop_requested.store(false, std::memory_order_relaxed);
    p->open_ok.store(false, std::memory_order_relaxed);
    p->running.store(false, std::memory_order_relaxed);
    p->rate.store(preferred_rate ? preferred_rate : 48000u, std::memory_order_relaxed);
    p->cb = nullptr;
    p->user_data = nullptr;

    p->ready_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    p->go_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    p->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!p->ready_event || !p->go_event || !p->stop_event) {
        p->close_events();
        return false;
    }

    p->worker = std::thread([self = p, preferred_rate] { self->thread_main(preferred_rate); });
    // Endpoint activation can hang in a broken audio driver: past a few seconds the worker is left to finish
    // (or not) on its own, holding its own state, and the sink reports a failure.
    if (WaitForSingleObject(p->ready_event, 5000) != WAIT_OBJECT_0) {
        p->stop_requested.store(true, std::memory_order_release);
        SetEvent(p->stop_event);
        p->worker.detach();
        p = std::make_shared<impl>();
        p->failed.store(true, std::memory_order_release);
        return false;
    }
    if (!p->open_ok.load(std::memory_order_acquire)) {
        stop();
        return false;
    }
    return true;
}

bool windows_spatial_sink::start(mix_callback_fn cb, void *user_data) {
    if (!p || !p->open_ok.load(std::memory_order_acquire) || !cb || !p->worker.joinable()) return false;
    p->cb = cb;
    p->user_data = user_data;
    p->running.store(true, std::memory_order_release);
    SetEvent(p->go_event);
    return true;
}

void windows_spatial_sink::stop() {
    if (!p) return;
    p->stop_requested.store(true, std::memory_order_release);
    if (p->stop_event) SetEvent(p->stop_event);
    if (p->worker.joinable()) p->worker.join();
    p->running.store(false, std::memory_order_release);
    p->open_ok.store(false, std::memory_order_release);
    p->close_events();
}

bool windows_spatial_sink::running() const noexcept {
    return p && p->running.load(std::memory_order_acquire);
}

bool windows_spatial_sink::invalidated() const noexcept {
    return p && p->invalidated.load(std::memory_order_acquire);
}

bool windows_spatial_sink::failed() const noexcept {
    return p && p->failed.load(std::memory_order_acquire);
}

u32 windows_spatial_sink::sample_rate() const noexcept {
    return p ? p->rate.load(std::memory_order_acquire) : 48000u;
}

windows_sound_output probe_windows_sound_output() {
    windows_sound_output out;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        com_ptr<IMMDeviceEnumerator> devices;
        com_ptr<IMMDevice> device;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                       devices.put())) &&
            SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, device.put_typed()))) {
            com_ptr<IPropertyStore> properties;
            if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, properties.put_typed()))) {
                PROPVARIANT value;
                PropVariantInit(&value);
                if (SUCCEEDED(properties->GetValue(form_factor_key, &value)) && value.vt == VT_UI4)
                    out.headphones = value.ulVal == Headphones || value.ulVal == Headset;
                PropVariantClear(&value);
            }
            com_ptr<ISpatialAudioClient> spatial;
            UINT32 objects = 0;
            if (SUCCEEDED(device->Activate(__uuidof(ISpatialAudioClient), CLSCTX_INPROC_SERVER, nullptr, spatial.put())) &&
                spatial->IsSpatialAudioStreamAvailable(__uuidof(ISpatialAudioObjectRenderStream), nullptr) == S_OK &&
                SUCCEEDED(spatial->GetMaxDynamicObjectCount(&objects)))
                out.spatial_objects = objects > 0;
            com_ptr<IAudioClient> client;
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put()))) {
                WAVEFORMATEX *mix = nullptr;
                if (SUCCEEDED(client->GetMixFormat(&mix)) && mix) {
                    out.mix_channels = mix->nChannels;
                    CoTaskMemFree(mix);
                }
            }
            out.spatial = out.spatial_objects || out.mix_channels > 2;
        }
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return out;
}

void open_windows_sound_settings() {
    ShellExecuteW(nullptr, L"open", L"ms-settings:sound", nullptr, nullptr, SW_SHOWNORMAL);
}

void watch_audio_output(bool on) {
    output_watch &watch = the_output_watch();
    std::lock_guard<std::mutex> hold(watch.lock);
    if (on == watch.worker.joinable()) return;
    if (on) {
        watch.stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!watch.stop_event) return;
        watch.worker = std::thread(output_watch_main, watch.stop_event);
        return;
    }
    SetEvent(watch.stop_event);
    watch.worker.join();
    CloseHandle(watch.stop_event);
    watch.stop_event = nullptr;
}

u32 audio_output_generation() { return g_output_generation.load(std::memory_order_acquire); }
#else
struct windows_spatial_sink::impl {};
windows_spatial_sink::windows_spatial_sink() : p(std::make_shared<impl>()) {}
windows_spatial_sink::~windows_spatial_sink() = default;
bool windows_spatial_sink::open(u32) { return false; }
bool windows_spatial_sink::start(mix_callback_fn, void *) { return false; }
void windows_spatial_sink::stop() {}
bool windows_spatial_sink::running() const noexcept { return false; }
bool windows_spatial_sink::invalidated() const noexcept { return false; }
bool windows_spatial_sink::failed() const noexcept { return false; }
u32 windows_spatial_sink::sample_rate() const noexcept { return 48000u; }
windows_sound_output probe_windows_sound_output() { return {}; }
void open_windows_sound_settings() {}
#endif
