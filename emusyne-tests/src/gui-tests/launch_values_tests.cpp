// The command line's machine files (--bios, --firmware, --hdd) last one launch: never in the settings file while nobody
// touches them, whatever the program notes of the machine it starts. A choice made by hand over one is used at once,
// saved, and stays after the launch, also when it is the launch's own value.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>

#include "app_settings.h"
#include "imgui.h"

namespace fs = std::filesystem;
static int failures = 0;

static void expect(const std::string &got, const std::string &wanted, const std::string &what) {
    if (got == wanted) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s: \"%s\", not \"%s\"\n", what.c_str(), got.c_str(), wanted.c_str());
}

struct file_choice {
    const char *name;
    std::function<std::string(const AppSettings &)> get;
    std::function<void(AppSettings &, const std::string &)> launch, by_hand, noted; // noted: by the program; none where it never does
};

int main() {
    ImGui::CreateContext();
    const fs::path folder = fs::temp_directory_path() / ("emusyne-launch-test-" + std::to_string(std::rand()) + std::to_string(reinterpret_cast<std::uintptr_t>(&failures)));
    fs::create_directories(folder);
#if defined(_WIN32)
    _putenv_s("APPDATA", folder.string().c_str());
#else
    setenv("HOME", folder.c_str(), 1);
    setenv("XDG_CONFIG_HOME", folder.c_str(), 1);
#endif
    const fs::path ini = AppSettings().ini_path();
    if (ini.string().rfind(folder.string(), 0) != 0) return 1;
    const auto path = [&](const char *name) { return (folder / name).string(); };
    constexpr jsm::systems xbox = jsm::systems::XBOX;

    const file_choice choices[] = {
        {"BIOS folder", [](const AppSettings &s) { return s.get_bios_dir("xbox"); },
         [](AppSettings &s, const std::string &p) { s.set_bios_dir_for_launch("xbox", p); },
         [](AppSettings &s, const std::string &p) { s.set_bios_dir("xbox", p.c_str()); }, {}},
        {"BIOS file", [](const AppSettings &s) { return s.get_bios_file("xbox", "Flash.bin"); },
         [](AppSettings &s, const std::string &p) { s.set_bios_file_for_launch("xbox", "Flash.bin", p, "in_the_zip.bin"); },
         [](AppSettings &s, const std::string &p) { s.set_bios_file("xbox", "Flash.bin", p.c_str()); }, {}},
        {"Xbox hard disk", [](const AppSettings &s) { return s.get_xbox_hard_disk(); },
         [](AppSettings &s, const std::string &p) { s.set_xbox_hard_disk_for_launch(p); },
         [](AppSettings &s, const std::string &p) { s.choose_xbox_hard_disk(p); },
         [](AppSettings &s, const std::string &p) { s.set_xbox_hard_disk(p); }},
        {"hard disk's slot", [](const AppSettings &s) { return s.get_resource_binding_path(xbox, "hard_disk"); },
         [](AppSettings &s, const std::string &p) { s.set_resource_binding_path_for_launch(xbox, "hard_disk", p); },
         [](AppSettings &s, const std::string &p) { s.choose_resource_binding_path(xbox, "hard_disk", p.c_str()); },
         [](AppSettings &s, const std::string &p) { s.set_resource_binding_path(xbox, "hard_disk", p.c_str()); }},
    };
    const auto in_file = [](const file_choice &c) {
        AppSettings s;
        s.load();
        return c.get(s);
    };
    for (const file_choice &c : choices) {
        const std::string before = path("before"), launch = path("launch"), chosen = path("chosen"), name = c.name;
        const auto start = [&](AppSettings &s) {
            fs::remove(ini);
            s.load();
            c.by_hand(s, before);
            c.launch(s, launch);
            expect(c.get(s), launch, name + ", the launch's is used");
        };
        {
            AppSettings s;
            start(s);
            s.save();
            expect(in_file(c), before, name + ", nobody touched: the file");
            if (c.noted) {
                c.noted(s, launch); // the machine started with it
                expect(in_file(c), before, name + ", noted by the program: the file");
                c.noted(s, path("other"));
                s.save();
                expect(in_file(c), before, name + ", another noted by the program: the file");
            }
            s.drop_launch_values();
            s.save();
            expect(c.get(s), before, name + ", after the launch");
            expect(in_file(c), before, name + ", after the launch: the file");
        }
        for (const std::string &by_hand : {chosen, launch, before, std::string()}) {
            AppSettings s;
            start(s);
            const std::string how = name + " set by hand to \"" + (by_hand.empty() ? "" : fs::path(by_hand).filename().string()) + "\"";
            c.by_hand(s, by_hand);
            expect(c.get(s), by_hand, how + ", at once");
            expect(in_file(c), by_hand, how + ", the file");
            s.load(); // the launch's other values go back in; this one is over
            expect(c.get(s), by_hand, how + ", after a load");
            s.drop_launch_values();
            s.save();
            expect(c.get(s), by_hand, how + ", after the launch");
            expect(in_file(c), by_hand, how + ", after the launch: the file");
        }
    }
    // A file of a zip: the launch's member goes with the launch's file.
    {
        fs::remove(ini);
        AppSettings s;
        s.load();
        s.set_bios_file_for_launch("xbox", "Flash.bin", path("launch.zip"), "in_the_zip.bin");
        s.set_bios_file("xbox", "Flash.bin", path("loose.bin").c_str());
        std::string member = "unset";
        expect(s.get_bios_file("xbox", "Flash.bin", &member), path("loose.bin"), "a loose file over a zip's");
        expect(member, "", "its member");
    }
    // One choice by hand leaves the launch's other values the launch's.
    {
        fs::remove(ini);
        AppSettings s;
        s.load();
        for (const file_choice &c : choices) c.launch(s, path("launch"));
        s.choose_xbox_hard_disk(path("chosen"));
        expect(s.has_launch_values() ? "yes" : "no", "yes", "the launch's other values stay");
        expect(in_file(choices[3]), "", "and stay out of the file");
        s.drop_launch_values();
        expect(choices[3].get(s), "", "and go with the launch");
        expect(choices[2].get(s), path("chosen"), "the choice stays");
    }
    fs::remove_all(folder);
    ImGui::DestroyContext();
    std::printf("launch values: %s\n", failures ? "FAILED" : "all checks passed");
    return failures ? 1 : 0;
}
