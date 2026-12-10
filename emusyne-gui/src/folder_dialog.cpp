#include "folder_dialog.h"

#ifdef _WIN32

#include <string>
#include <windows.h>
#include <shobjidl.h>

namespace {

std::wstring widen(const char *s)
{
    if (!s || !*s) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), n);
    return out;
}

std::string narrow(const wchar_t *s)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    return out;
}

}

// tinyfiledialogs picks folders with SHBrowseForFolder, the tree dialog from Windows 95; the common item dialog
// in folder mode is the one Explorer and other current apps use.
const char *select_folder_dialog(const char *title, const char *start_path)
{
    static std::string picked;
    bool ok = false;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    IFileOpenDialog *dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        const std::wstring wtitle = widen(title);
        if (!wtitle.empty()) dialog->SetTitle(wtitle.c_str());

        // A start folder that no longer exists is skipped: the dialog opens where it last was.
        const std::wstring wstart = widen(start_path);
        IShellItem *start = nullptr;
        if (!wstart.empty() && SUCCEEDED(SHCreateItemFromParsingName(wstart.c_str(), nullptr, IID_PPV_ARGS(&start)))) {
            dialog->SetFolder(start);
            start->Release();
        }

        if (SUCCEEDED(dialog->Show(GetActiveWindow()))) {
            IShellItem *result = nullptr;
            if (SUCCEEDED(dialog->GetResult(&result))) {
                wchar_t *path = nullptr;
                if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    picked = narrow(path);
                    ok = !picked.empty();
                    CoTaskMemFree(path);
                }
                result->Release();
            }
        }
        dialog->Release();
    }

    if (SUCCEEDED(com)) CoUninitialize();
    return ok ? picked.c_str() : nullptr;
}

#else

#include "tinyfiledialogs.h"

const char *select_folder_dialog(const char *title, const char *start_path)
{
    return tinyfd_selectFolderDialog(title, start_path);
}

#endif
