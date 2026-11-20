#include "spatial_sound_win.h"

#if defined(_WIN32)
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <spatialaudioclient.h>
#include <shellapi.h>

namespace {
template<typename T> struct com_ptr {
    T *p{};
    ~com_ptr() { if (p) p->Release(); }
    void **put() { return reinterpret_cast<void **>(&p); }
    T *operator->() const { return p; }
};
// PKEY_AudioEndpoint_FormFactor: an EndpointFormFactor.
const PROPERTYKEY form_factor_key{{0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}}, 0};
}

windows_sound_output probe_windows_sound_output() {
    windows_sound_output out;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        com_ptr<IMMDeviceEnumerator> devices;
        com_ptr<IMMDevice> device;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                       devices.put())) &&
            SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, reinterpret_cast<IMMDevice **>(device.put())))) {
            com_ptr<IPropertyStore> properties;
            if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, reinterpret_cast<IPropertyStore **>(properties.put())))) {
                PROPVARIANT value;
                PropVariantInit(&value);
                if (SUCCEEDED(properties->GetValue(form_factor_key, &value)) && value.vt == VT_UI4)
                    out.headphones = value.ulVal == Headphones || value.ulVal == Headset;
                PropVariantClear(&value);
            }
            // Windows offers an object stream with spatial sound off too, rendered to the output's own
            // channels; a spatial sound format on gives it dynamic objects.
            com_ptr<ISpatialAudioClient> spatial;
            UINT32 objects = 0;
            if (SUCCEEDED(device->Activate(__uuidof(ISpatialAudioClient), CLSCTX_INPROC_SERVER, nullptr, spatial.put())) &&
                spatial->IsSpatialAudioStreamAvailable(__uuidof(ISpatialAudioObjectRenderStream), nullptr) == S_OK &&
                SUCCEEDED(spatial->GetMaxDynamicObjectCount(&objects)))
                out.spatial = objects > 0;
            com_ptr<IAudioClient> client;
            if (!out.spatial && SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put()))) {
                WAVEFORMATEX *mix = nullptr;
                if (SUCCEEDED(client->GetMixFormat(&mix)) && mix) {
                    out.spatial = mix->nChannels > 2;
                    CoTaskMemFree(mix);
                }
            }
        }
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return out;
}

void open_windows_sound_settings() {
    ShellExecuteW(nullptr, L"open", L"ms-settings:sound", nullptr, nullptr, SW_SHOWNORMAL);
}
#else
windows_sound_output probe_windows_sound_output() { return {}; }
void open_windows_sound_settings() {}
#endif
