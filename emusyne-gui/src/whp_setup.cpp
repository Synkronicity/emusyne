#include "whp_setup.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>

#include "helpers/test_env.h"

#if defined(_WIN32) && defined(EMUSYNE_HAS_WHP)
#include <windows.h>
#include <shellapi.h>
#include <wbemidl.h>
#include <intrin.h>
#endif

namespace whp_setup {

namespace {

const char *test_case() {
    const char *value = test_env("EMUSYNE_TEST_WHP_CASE");
    return value && *value ? value : nullptr;
}

bool test_case_is(const char *name) {
    const char *value = test_case();
    return value && !std::strcmp(value, name);
}

} // namespace

bool supported() {
#if defined(_WIN32) && defined(EMUSYNE_HAS_WHP)
    return true;
#else
    return false;
#endif
}

bool test_unavailable() { return supported() && test_case() != nullptr; }

facts read_facts(long long restart_asked_at) {
    facts f;
    if (test_unavailable()) {
        f.dll = !test_case_is("feature_off") && !test_case_is("restart_pending");
        f.firmware = !test_case_is("firmware_off");
        f.hypervisor = false;
        f.restart_pending = test_case_is("restart_pending");
        return f;
    }
#if defined(_WIN32) && defined(EMUSYNE_HAS_WHP)
    if (HMODULE dll = LoadLibraryExW(L"WinHvPlatform.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        f.dll = true;
        FreeLibrary(dll);
    }
    f.firmware = IsProcessorFeaturePresent(PF_VIRT_FIRMWARE_ENABLED) != FALSE;
    int registers[4]{};
    __cpuid(registers, 1);
    f.hypervisor = (static_cast<unsigned>(registers[2]) >> 31) & 1;
    // Windows started after DISM asked for the restart: its boot is later than the ask.
    if (restart_asked_at > 0) {
        const long long now = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const long long booted = now - static_cast<long long>(GetTickCount64() / 1000);
        f.restart_pending = booted < restart_asked_at;
    }
#else
    (void)restart_asked_at;
#endif
    return f;
}

reason why(const facts &f) {
    if (f.restart_pending) return reason::restart_pending;
    if (!f.firmware) return reason::firmware_off;
    if (!f.dll) return reason::feature_off;
    if (!f.hypervisor) return reason::hypervisor_off;
    return reason::unknown;
}

bool offers_enable(reason r, const facts &f) {
    return supported() && !f.dll && (r == reason::feature_off || r == reason::firmware_off);
}

std::string title(reason r) {
    switch (r) {
    case reason::feature_off: return "Windows Hypervisor Platform is off";
    case reason::restart_pending: return "Restart Windows to finish turning on Windows Hypervisor Platform";
    case reason::firmware_off: return "Virtualization is off in this PC's firmware";
    case reason::hypervisor_off: return "Windows started without its hypervisor";
    case reason::unknown: break;
    }
    return "Windows Hypervisor Platform is not running";
}

std::string explanation(reason r, const facts &f) {
    const std::string feature_steps =
        "To turn it on yourself: open Turn Windows features on or off, tick Windows Hypervisor Platform, then "
        "restart Windows.";
    const std::string slower = "Some other virtual machine programs can run slower while it is on.";
    switch (r) {
    case reason::feature_off:
        return "The Xbox and the PC run on Windows' own hypervisor, which needs the Windows feature Windows "
               "Hypervisor Platform. It is off on this PC.\n\n"
               "Emusyne can turn it on for you: Windows asks for an administrator's permission, and the PC then "
               "needs a restart. " + slower + "\n\n" + feature_steps;
    case reason::restart_pending:
        return "Windows Hypervisor Platform is turned on. Windows needs a restart before the Xbox and the PC can "
               "use it.";
    case reason::firmware_off: {
        std::string text =
            "The Xbox and the PC need the processor's virtualization, which is turned off in this PC's firmware "
            "(BIOS or UEFI) settings.\n\n"
            "Restart into the firmware settings and turn on Intel Virtualization Technology (VT-x) or AMD-V (often "
            "called SVM Mode), then start Windows again.";
        if (!f.dll) text += "\n\nThe Windows feature Windows Hypervisor Platform is off too. " + slower + "\n\n" +
                            feature_steps;
        return text;
    }
    case reason::hypervisor_off:
        return "Windows Hypervisor Platform is on and virtualization is on in the firmware, but Windows started "
               "without its hypervisor (its boot setting hypervisorlaunchtype is off, for example).\n\n"
               "To start it again: open a Command Prompt as administrator, run\n"
               "    bcdedit /set hypervisorlaunchtype auto\n"
               "then restart Windows.";
    case reason::unknown: break;
    }
    return "The Windows Hypervisor Platform is not running. Turn on Windows Hypervisor Platform in Windows "
           "Features (Turn Windows features on or off), make sure virtualization (Intel VT-x or AMD-V/SVM) is "
           "enabled in the PC's firmware settings, then restart Windows.";
}

std::string failure_text(int exit_code) {
    char code[32];
    std::snprintf(code, sizeof code, "%d", exit_code);
    return std::string("Windows could not turn on Windows Hypervisor Platform (DISM ended with code ") + code +
           ").\n\nTo turn it on yourself: open Turn Windows features on or off, tick Windows Hypervisor Platform, "
           "then restart Windows.";
}

#if defined(_WIN32) && defined(EMUSYNE_HAS_WHP)

namespace {

const char *feature_state(long state) {
    switch (state) {
    case 1: return "on";
    case 2: return "off";
    case 3: return "absent";
    default: return "unknown";
    }
}

// The optional features' install states, by WMI (Win32_OptionalFeature): no administrator needed.
void log_features() {
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
    IWbemLocator *locator = nullptr;
    IWbemServices *services = nullptr;
    IEnumWbemClassObject *rows = nullptr;
    BSTR space = SysAllocString(L"ROOT\\CIMV2"), language = SysAllocString(L"WQL"),
         query = SysAllocString(L"SELECT Name, InstallState FROM Win32_OptionalFeature WHERE "
                                L"Name = 'HypervisorPlatform' OR Name = 'VirtualMachinePlatform'");
    std::string platform = "unknown", machine = "unknown";
    if (SUCCEEDED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator,
                                   reinterpret_cast<void **>(&locator))) &&
        SUCCEEDED(locator->ConnectServer(space, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services)) &&
        SUCCEEDED(CoSetProxyBlanket(services, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL,
                                    RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE)) &&
        SUCCEEDED(services->ExecQuery(language, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                      nullptr, &rows))) {
        IWbemClassObject *row = nullptr;
        ULONG got = 0;
        while (rows->Next(WBEM_INFINITE, 1, &row, &got) == S_OK && got) {
            VARIANT name, state;
            VariantInit(&name);
            VariantInit(&state);
            if (SUCCEEDED(row->Get(L"Name", 0, &name, nullptr, nullptr)) &&
                SUCCEEDED(row->Get(L"InstallState", 0, &state, nullptr, nullptr)) && name.vt == VT_BSTR) {
                const long value = state.vt == VT_I4 ? state.lVal : state.vt == VT_UI4 ? static_cast<long>(state.ulVal) : -1;
                if (!wcscmp(name.bstrVal, L"HypervisorPlatform")) platform = feature_state(value);
                else if (!wcscmp(name.bstrVal, L"VirtualMachinePlatform")) machine = feature_state(value);
            }
            VariantClear(&name);
            VariantClear(&state);
            row->Release();
        }
    }
    if (rows) rows->Release();
    if (services) services->Release();
    if (locator) locator->Release();
    SysFreeString(space);
    SysFreeString(language);
    SysFreeString(query);
    CoUninitialize();
    std::fprintf(stderr, "[whp] Windows features: HypervisorPlatform %s, VirtualMachinePlatform %s\n",
                 platform.c_str(), machine.c_str());
}

void run_enable(std::shared_ptr<job_status> j) {
    if (test_unavailable()) {
        const char *outcome = test_env("EMUSYNE_TEST_WHP_DISM");
        std::fprintf(stderr, "[whp] test env: DISM not run, its outcome taken as %s\n", outcome ? outcome : "3010");
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        if (outcome && !std::strcmp(outcome, "declined")) {
            std::fprintf(stderr, "[whp] the administrator's permission was not given (test env)\n");
            j->state = job_state::declined;
            return;
        }
        const int code = outcome ? std::atoi(outcome) : 3010;
        j->exit_code = code;
        j->state = code == 0 || code == 3010 ? job_state::restart_needed : job_state::failed;
        return;
    }
    // ShellExecuteEx wants COM on its thread.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    wchar_t system[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(system, MAX_PATH);
    const std::wstring dism = std::wstring(system, length) + L"\\dism.exe";
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    info.lpFile = dism.c_str();
    info.lpParameters = L"/online /enable-feature /featurename:HypervisorPlatform /all /norestart";
    info.nShow = SW_HIDE;
    std::fprintf(stderr, "[whp] asking Windows (UAC) to run DISM: /online /enable-feature "
                         "/featurename:HypervisorPlatform /all /norestart\n");
    if (!ShellExecuteExW(&info)) {
        const DWORD error = GetLastError();
        if (error == ERROR_CANCELLED) {
            std::fprintf(stderr, "[whp] the administrator's permission was not given\n");
            j->state = job_state::declined;
        } else {
            std::fprintf(stderr, "[whp] DISM could not be started (error %lu)\n", error);
            j->exit_code = static_cast<int>(error);
            j->state = job_state::failed;
        }
        if (SUCCEEDED(com)) CoUninitialize();
        return;
    }
    std::fprintf(stderr, "[whp] DISM is turning the feature on\n");
    DWORD code = 1;
    if (info.hProcess) {
        WaitForSingleObject(info.hProcess, INFINITE);
        if (!GetExitCodeProcess(info.hProcess, &code)) code = 1;
        CloseHandle(info.hProcess);
    }
    std::fprintf(stderr, "[whp] DISM ended with code %lu%s\n", code,
                 code == 3010 ? " (a restart finishes it)" : code == 0 ? " (on)" : "");
    j->exit_code = static_cast<int>(code);
    j->state = code == 0 || code == 3010 ? job_state::restart_needed : job_state::failed;
    if (SUCCEEDED(com)) CoUninitialize();
}

} // namespace

void log_startup(bool available) {
    const facts f = read_facts(0);
    std::fprintf(stderr, "[whp] platform %s%s: WinHvPlatform.dll %s, hypervisor %s, firmware virtualization %s\n",
                 available ? "available" : "unavailable", test_unavailable() ? " (test env)" : "",
                 f.dll ? "present" : "missing", f.hypervisor ? "running" : "not running", f.firmware ? "on" : "off");
    std::thread(log_features).detach();
}

void start_enable(job &j) {
    if (j.state() == job_state::running) return;
    j.status = std::make_shared<job_status>();
    j.status->state = job_state::running;
    std::thread(run_enable, j.status).detach();
}

bool restart_windows(std::string &error) {
    if (test_unavailable()) {
        std::fprintf(stderr, "[whp] restart chosen (test env: Windows not restarted)\n");
        return true;
    }
    std::fprintf(stderr, "[whp] restarting Windows, as chosen\n");
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        TOKEN_PRIVILEGES privileges{};
        privileges.PrivilegeCount = 1;
        privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        if (LookupPrivilegeValueW(nullptr, L"SeShutdownPrivilege", &privileges.Privileges[0].Luid))
            AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr);
        CloseHandle(token);
    }
    if (ExitWindowsEx(EWX_REBOOT, SHTDN_REASON_MAJOR_OPERATINGSYSTEM | SHTDN_REASON_MINOR_RECONFIG |
                                      SHTDN_REASON_FLAG_PLANNED))
        return true;
    char text[128];
    std::snprintf(text, sizeof text, "Windows did not restart (error %lu). Restart it from the Start menu.",
                  GetLastError());
    error = text;
    std::fprintf(stderr, "[whp] %s\n", text);
    return false;
}

#else

void log_startup(bool) {}
void start_enable(job &j) { j.status->state = job_state::failed; }
bool restart_windows(std::string &error) {
    error = "Restart the computer from its own menu.";
    return false;
}

#endif

} // namespace whp_setup
