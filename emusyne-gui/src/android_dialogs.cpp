// The GUI's dialogs on Android, which has no zenity or kdialog for tinyfiledialogs to run: files and folders
// through the system's picker (EmusyneActivity.pickPath), messages through SDL's message box.
#if defined(__ANDROID__)
#include <SDL3/SDL.h>
#include <jni.h>
#include <cstdio>
#include <cstring>
#include <string>
#include "tinyfiledialogs.h"
#include "app_trace.h"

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
        app_trace::mark("the system's picker opens (%s)", kind == 0 ? "a folder" : kind == 1 ? "a file" : "a file to save");
        app_trace::ui_waiting(true);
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
        app_trace::ui_waiting(false);
        app_trace::mark("the system's picker closed: %s", result ? result : "nothing chosen");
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
