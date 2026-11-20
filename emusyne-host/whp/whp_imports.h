#pragma once
#include <windows.h>
#include <cstring>
namespace whp {
inline bool redirect_import(const char *wanted, void *replacement) {
    auto *image = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(image);
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(image + dos->e_lfanew);
    const auto directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress) return true;
    auto *descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(image + directory.VirtualAddress);
    for (; descriptor->Name; ++descriptor) {
        if (!descriptor->OriginalFirstThunk) continue;
        auto *names = reinterpret_cast<IMAGE_THUNK_DATA64 *>(image + descriptor->OriginalFirstThunk);
        auto *slots = reinterpret_cast<IMAGE_THUNK_DATA64 *>(image + descriptor->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            auto *name = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(image + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char *>(name->Name), wanted)) continue;
            DWORD old_protect{}, ignored{};
            if (!VirtualProtect(&slots->u1.Function, sizeof(void *), PAGE_READWRITE, &old_protect)) return false;
            InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&slots->u1.Function), replacement);
            if (!VirtualProtect(&slots->u1.Function, sizeof(void *), old_protect, &ignored)) return false;
        }
    }
    return true;
}
}
