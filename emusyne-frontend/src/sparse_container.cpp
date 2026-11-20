#include "sparse_container.h"

#include "helpers/machine_container.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include <filesystem>
#include <string>
#include <string_view>

namespace {
// NTFS allocates every byte up to a write unless a file is marked sparse. A filesystem without sparse
// files refuses the mark: FAT32, exFAT.
bool create_sparse_file(std::string_view path) {
    const std::wstring wide = std::filesystem::path(path).wstring();
    HANDLE handle = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD returned = 0;
    DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr);
    CloseHandle(handle);
    return true;
}
}
#endif

void install_sparse_containers() {
#if defined(_WIN32)
    machine_container::set_new_file_creator(&create_sparse_file);
#endif
}
