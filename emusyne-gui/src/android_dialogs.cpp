// The GUI's dialogs on Android, which has no zenity or kdialog for tinyfiledialogs to run: files and folders
// through the system's picker (EmusyneActivity.pickPath), messages through SDL's message box.
#if defined(__ANDROID__)
#include <SDL3/SDL.h>
#include <jni.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <dlfcn.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>
#include "tinyfiledialogs.h"

namespace {
std::string picked;

char *pick(int kind, const char *start, const char *name) {
    auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
    auto activity = env ? static_cast<jobject>(SDL_GetAndroidActivity()) : nullptr;
    if (!activity) return nullptr;
    char *result = nullptr;
    jclass type = env->GetObjectClass(activity);
    jmethodID method = type ? env->GetMethodID(type, "pickPath", "(ILjava/lang/String;Ljava/lang/String;)Ljava/lang/String;") : nullptr;
    if (method) {
        jstring jstart = env->NewStringUTF(start ? start : "");
        jstring jname = env->NewStringUTF(name ? name : "");
        auto path = static_cast<jstring>(env->CallObjectMethod(activity, method, kind, jstart, jname));
        if (!env->ExceptionCheck() && path) {
            if (const char *chars = env->GetStringUTFChars(path, nullptr)) {
                picked = chars;
                env->ReleaseStringUTFChars(path, chars);
                result = picked.data();
            }
        }
        if (path) env->DeleteLocalRef(path);
        env->DeleteLocalRef(jname);
        env->DeleteLocalRef(jstart);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (type) env->DeleteLocalRef(type);
    env->DeleteLocalRef(activity);
    return result;
}

std::string file_name(const char *path) {
    if (!path || !*path) return {};
    const char *slash = std::strrchr(path, '/');
    return slash ? slash + 1 : path;
}
}

namespace {
// A fatal signal's report goes straight to the log file: stderr reaches it through a pipe and a thread that
// die with the process.
int crash_fd = -1;
struct sigaction crash_old[32];

void crash_put(const char *text) {
    if (crash_fd >= 0) (void)!write(crash_fd, text, std::strlen(text));
}

void crash_frame(uintptr_t pc) {
    char line[320];
    Dl_info info{};
    if (pc && dladdr(reinterpret_cast<void *>(pc), &info) && info.dli_fname) {
        const char *slash = std::strrchr(info.dli_fname, '/');
        std::snprintf(line, sizeof line, "  %s+0x%zx %s\n",
                      slash ? slash + 1 : info.dli_fname, static_cast<size_t>(pc - reinterpret_cast<uintptr_t>(info.dli_fbase)),
                      info.dli_sname ? info.dli_sname : "");
    } else {
        std::snprintf(line, sizeof line, "  0x%zx\n", static_cast<size_t>(pc));
    }
    crash_put(line);
}

_Unwind_Reason_Code crash_unwind(_Unwind_Context *context, void *count) {
    crash_frame(_Unwind_GetIP(context));
    return ++*static_cast<int *>(count) < 40 ? _URC_NO_REASON : _URC_END_OF_STACK;
}

void on_fatal_signal(int signal, siginfo_t *info, void *context) {
    char line[200];
    std::snprintf(line, sizeof line, "\n[crash] signal %d (code %d) at %p in thread %d\n", signal, info->si_code,
                  info->si_addr, static_cast<int>(gettid()));
    crash_put(line);
    const auto *uc = static_cast<const ucontext_t *>(context);
    crash_put("[crash] pc, lr:\n");
    crash_frame(static_cast<uintptr_t>(uc->uc_mcontext.pc));
    crash_frame(static_cast<uintptr_t>(uc->uc_mcontext.regs[30]));
    crash_put("[crash] stack:\n");
    int count = 0;
    _Unwind_Backtrace(crash_unwind, &count);
    sigaction(signal, &crash_old[signal], nullptr);
    // A fault returns to its instruction, which faults again under the old handler (the system's report);
    // a signal sent (abort, kill) is sent again.
    if (info->si_code <= 0) raise(signal);
}
}

void android_crash_reporter(int log_fd) {
    if (crash_fd >= 0 || log_fd < 0) return;
    crash_fd = log_fd;
    struct sigaction action{};
    action.sa_sigaction = on_fatal_signal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP}) sigaction(signal, &action, &crash_old[signal]);
}

bool android_headset() {
    static const bool present = [] {
        auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
        auto activity = env ? static_cast<jobject>(SDL_GetAndroidActivity()) : nullptr;
        if (!activity) return false;
        jclass type = env->GetObjectClass(activity);
        jmethodID method = type ? env->GetMethodID(type, "isHeadset", "()Z") : nullptr;
        const bool found = method && env->CallBooleanMethod(activity, method);
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (type) env->DeleteLocalRef(type);
        env->DeleteLocalRef(activity);
        return found;
    }();
    return present;
}

extern "C" {
char *tinyfd_selectFolderDialog(char const *, char const *aDefaultPath) {
    return pick(0, aDefaultPath, nullptr);
}

char *tinyfd_openFileDialog(char const *, char const *aDefaultPathAndOrFile, int, char const *const *, char const *, int) {
    return pick(1, aDefaultPathAndOrFile, nullptr);
}

char *tinyfd_saveFileDialog(char const *, char const *aDefaultPathAndOrFile, int, char const *const *, char const *) {
    return pick(2, aDefaultPathAndOrFile, file_name(aDefaultPathAndOrFile).c_str());
}

int tinyfd_messageBox(char const *aTitle, char const *aMessage, char const *aDialogType, char const *aIconType,
                      int aDefaultButton) {
    const std::string kind = aDialogType ? aDialogType : "ok";
    SDL_MessageBoxButtonData buttons[3]{};
    int count = 0;
    if (kind == "okcancel") {
        buttons[count++] = {0, 1, "OK"};
        buttons[count++] = {0, 0, "Cancel"};
    } else if (kind == "yesno") {
        buttons[count++] = {0, 1, "Yes"};
        buttons[count++] = {0, 0, "No"};
    } else if (kind == "yesnocancel") {
        buttons[count++] = {0, 1, "Yes"};
        buttons[count++] = {0, 2, "No"};
        buttons[count++] = {0, 0, "Cancel"};
    } else {
        buttons[count++] = {0, 1, "OK"};
    }
    for (int i = 0; i < count; ++i)
        if (buttons[i].buttonID == aDefaultButton) buttons[i].flags = SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT;
    const std::string icon = aIconType ? aIconType : "";
    SDL_MessageBoxData data{};
    data.flags = icon == "error" ? SDL_MESSAGEBOX_ERROR : icon == "warning" ? SDL_MESSAGEBOX_WARNING : SDL_MESSAGEBOX_INFORMATION;
    data.title = aTitle ? aTitle : "";
    data.message = aMessage ? aMessage : "";
    data.numbuttons = count;
    data.buttons = buttons;
    int chosen = 0;
    if (!SDL_ShowMessageBox(&data, &chosen)) return kind == "ok" ? 1 : 0;
    return chosen;
}

int tinyfd_notifyPopup(char const *aTitle, char const *aMessage, char const *) {
    std::fprintf(stderr, "%s%s%s\n", aTitle ? aTitle : "", aTitle && aMessage ? ": " : "", aMessage ? aMessage : "");
    if (aMessage && *aMessage) SDL_ShowAndroidToast(aMessage, 1, -1, 0, 0);
    return 1;
}
}
#endif
