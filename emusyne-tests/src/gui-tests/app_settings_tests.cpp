// The settings' values (settings_table.h) against the text the ini keeps: each reads as the getters by name read it,
// whatever the text; setting one writes what the setters by name write; and a transient or a launch's value stays out
// of the file until it is set for good. The hotkeys (hotkey_table.h) likewise.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <utility>

#include "app_settings.h"
#include "imgui.h"

namespace fs = std::filesystem;
static int failures = 0;

static void expect(bool ok, const char *what, const std::string &detail = {}) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, detail.c_str());
}

static fs::path folder, ini;

static void write_ini(const std::string &text) { std::ofstream(ini, std::ios::binary) << text; }
static std::string read_ini() {
    std::ifstream in(ini, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// What the getters by name return for a row, as the array's bits.
template <setting id>
static u32 by_name(const AppSettings &s) {
    constexpr setting_row row = setting_rows[static_cast<size_t>(id)];
    const std::string key(row.key);
    if constexpr (row.kind == setting_kind::yes_no) return setting_bits(s.get_setting_bool(key.c_str(), row.initial != 0));
    else if constexpr (row.kind == setting_kind::yes_if_1) return setting_bits(s.get_setting_string(key.c_str(), "") == "1");
    else if constexpr (row.kind == setting_kind::whole) return setting_bits(s.get_setting_int(key.c_str(), setting_from_bits<i32>(row.initial)));
    else if constexpr (row.kind == setting_kind::real || row.kind == setting_kind::real_4)
        return setting_bits(s.get_setting_float(key.c_str(), setting_from_bits<f32>(row.initial)));
    else try { return static_cast<u32>(std::stoul(s.get_setting_string(key.c_str(), ""))); } catch (...) { return row.initial; }
}

template <typename F, size_t... i>
static void each_setting(F &&f, std::index_sequence<i...>) { (f.template operator()<static_cast<setting>(i)>(), ...); }
template <typename F>
static void each_setting(F &&f) { each_setting(std::forward<F>(f), std::make_index_sequence<setting_count>{}); }

static void expect_as_by_name(const AppSettings &s, const std::string &when) {
    each_setting([&]<setting id>() {
        const std::string key(setting_rows[static_cast<size_t>(id)].key);
        expect(setting_bits(s.get<id>()) == by_name<id>(s), "a value is what its getter by name reads", key + " " + when);
        // A text that is a value reads the same whatever the default.
        constexpr setting_kind kind = setting_rows[static_cast<size_t>(id)].kind;
        const bool value = kind == setting_kind::yes_if_1 ? s.get_setting_string(key.c_str(), "\x01") != "\x01"
                         : kind == setting_kind::size ? by_name<id>(s) != 0
                         : kind == setting_kind::real || kind == setting_kind::real_4
                             ? setting_bits(s.get_setting_float(key.c_str(), 1.5f)) == setting_bits(s.get_setting_float(key.c_str(), 2.5f))
                             : s.get_setting_int(key.c_str(), 1) == s.get_setting_int(key.c_str(), 2);
        if (kind != setting_kind::size || value) expect(s.is_set(id) == value, "is_set", key + " " + when);
    });
}

// The getters with names of their own, where they add no limits to the text's value.
static void expect_as_own_getters(const AppSettings &s, const std::string &when) {
    const auto same = [&](bool ok, const char *key) { expect(ok, "a value is what its own getter reads", std::string(key) + " " + when); };
    same(s.get<setting::ff_speed>() == s.get_ff_speed_global(), "ff_speed");
    same(s.get<setting::persistent_store_sync_on_pause>() == s.get_persistent_store_sync_on_pause(), "persistent_store_sync_on_pause");
    same(s.get<setting::rtc_default_user>() == s.get_rtc_default_user(), "rtc_default_user");
    same(s.get<setting::fullscreen>() == s.get_fullscreen(), "fullscreen");
    same(s.get<setting::show_save_manager>() == s.get_show_save_manager(), "show_save_manager");
    same(s.get<setting::show_media>() == s.get_show_media(), "show_media");
    same(s.get<setting::states_in_saves_dir>() == s.get_states_in_saves_dir_global(), "states_in_saves_dir");
    same(s.get<setting::sram_in_saves_dir>() == s.get_sram_in_saves_dir_global(), "sram_in_saves_dir");
    same(s.get<setting::restore_persistent_stores_from_state>() == s.get_restore_persistent_stores_from_state_global(),
         "restore_persistent_stores_from_state");
    same(s.get<setting::show_virtual_controller>() == s.get_show_virtual_controller_global(), "show_virtual_controller");
    same(s.get<setting::show_virtual_keyboard>() == s.get_show_virtual_keyboard_global(), "show_virtual_keyboard");
    same(s.get<setting::stick_as_dpad>() == s.get_stick_as_dpad(), "stick_as_dpad");
}

static void values_follow_the_text() {
    // No ini at all, then each text for every setting at once.
    fs::remove(ini);
    {
        AppSettings s;
        expect_as_by_name(s, "before a load");
        s.load();
        expect_as_by_name(s, "with no ini");
        expect_as_own_getters(s, "with no ini");
        // The getters with limits of their own, at the defaults, which are inside them.
        expect(s.get<setting::recent_limit>() == s.get_recent_limit(), "recent_limit's default");
        expect(s.get<setting::on_boot>() == static_cast<i32>(s.get_on_boot_action()), "on_boot's default");
        expect(s.get<setting::audio_prime_padding>() == s.get_audio_prime_padding(), "audio_prime_padding's default");
        expect(s.get<setting::persistent_store_sync_interval_ms>() == s.get_persistent_store_sync_interval_ms(), "sync interval's default");
        expect(s.get<setting::virtual_scale>() == s.get_virtual_scale(), "virtual_scale's default");
    }
    for (const char *text : {"0", "1", "2", "-1", "007", "+5", "12abc", "abc", "", "yes", "true", "0.5", "1e3", "-0.25", "48000",
                             "2147483647", "2147483648", "99999999999999999999", "nan", "0x10", "1 2", "\xc3\xa9"}) {
        std::string all = "[settings]\n";
        for (const setting_row &row : setting_rows) all += std::string(row.key) + "=" + text + "\n";
        write_ini(all);
        AppSettings s;
        s.load();
        expect_as_by_name(s, std::string("from \"") + text + "\"");
        expect_as_own_getters(s, std::string("from \"") + text + "\"");
        const AppSettings copy = s;
        expect_as_by_name(copy, "in a copy");
    }
}

// Every kind of change: the values are the text's after each.
static void values_follow_changes() {
    write_ini("[settings]\nperf_log=1\nsnap_refresh=0\n");
    AppSettings s;
    s.load();
    s.set_setting_bool("snap_refresh", true);
    s.set_setting_int("perf_log", 0);
    s.set_setting_float("virtual_scale", 1.25f);
    s.set_fullscreen(true);
    s.set_ff_speed_global(300);
    s.set_states_in_saves_dir_global(true);
    expect_as_by_name(s, "after setters by name");
    expect(s.get<setting::snap_refresh>() && !s.get<setting::perf_log>() && s.get<setting::virtual_scale>() == 1.25f &&
               s.get<setting::fullscreen>() && s.get<setting::ff_speed>() == 300 && s.get<setting::states_in_saves_dir>(),
           "setters by name reach the values");
    s.set_launch_value("settings", "perf_log", "5");
    s.set_launch_value("settings", "fullscreen", std::nullopt);
    expect(s.get<setting::perf_log>() == 5 && !s.get<setting::fullscreen>() && !s.is_set(setting::fullscreen), "a launch's values");
    expect_as_by_name(s, "with a launch's values");
    s.load();
    expect(s.get<setting::perf_log>() == 5 && !s.is_set(setting::fullscreen), "a launch's values stay over a load");
    s.drop_launch_values();
    expect(s.get<setting::perf_log>() == 0 && s.get<setting::fullscreen>(), "the saved values come back");
    expect_as_by_name(s, "after the launch");
}

// Setting a value writes the file a setter by name writes.
static void setting_writes_as_by_name() {
    const std::string start = "[settings]\nperf_log=1\nunknown_key=Kept As It Is\n[not a section of ours]\nodd = 1 ; text\n";
    const auto both = [&](const char *what, auto &&by_value, auto &&named) {
        std::string files[2];
        for (const int i : {0, 1}) {
            write_ini(start);
            AppSettings s;
            s.load();
            if (i) named(s);
            else by_value(s);
            expect_as_by_name(s, what);
            files[i] = read_ini();
        }
        expect(files[0] == files[1], "the same file either way", what);
        expect(files[0].find("Kept As It Is") != std::string::npos, "a key we do not know stays", what);
    };
    both("yes_no", [](AppSettings &s) { s.set<setting::snap_refresh>(true); }, [](AppSettings &s) { s.set_setting_bool("snap_refresh", true); });
    both("yes_if_1", [](AppSettings &s) { s.set<setting::sram_in_saves_dir>(true); }, [](AppSettings &s) { s.set_setting_string("sram_in_saves_dir", "1"); });
    both("whole", [](AppSettings &s) { s.set<setting::perf_log>(-7); }, [](AppSettings &s) { s.set_setting_int("perf_log", -7); });
    both("size", [](AppSettings &s) { s.set<setting::audio_output_rate>(48000); }, [](AppSettings &s) { s.set_setting_string("audio_output_rate", "48000"); });
    both("real_4", [](AppSettings &s) { s.set<setting::virtual_scale>(0.9f); }, [](AppSettings &s) { s.set_setting_string("virtual_scale", "0.9000"); });
    for (const f32 value : {0.1f, 1.0f, 2.5f, 0.333333f, 1000.0f, -0.0f})
        both("real", [=](AppSettings &s) { s.set<setting::fps_camera_move_speed>(value); },
             [=](AppSettings &s) { s.set_setting_float("fps_camera_move_speed", value); });
    both("the default, not in the file yet", [](AppSettings &s) { s.set<setting::trace_log>(0); },
         [](AppSettings &s) { s.set_setting_int("trace_log", 0); });
}

// The recent lists are cut to the limit of the file that loads, not of the one before.
static void a_load_uses_its_own_limit() {
    std::string games;
    for (int i = 0; i < 6; ++i) {
        const fs::path game = folder / ("game" + std::to_string(i) + ".iso");
        std::ofstream(game) << "x";
        games += std::to_string(i) + "=xbox.lle:" + game.string() + "\n";
    }
    AppSettings s;
    for (const int limit : {2, 5, 1}) {
        write_ini("[settings]\nrecent_limit=" + std::to_string(limit) + "\n[recent]\n" + games);
        s.load();
        expect(static_cast<int>(s.get_recent().size()) == limit, "the recent list's length", std::to_string(s.get_recent().size()) + " of " + std::to_string(limit));
    }
    s.set_recent_limit(3);
    expect(read_ini().find("recent_limit=3") != std::string::npos, "the limit is saved");
}

static void what_is_kept_is_not_written() {
    write_ini("[settings]\nperf_log=1\ntrace_log=01\n");
    AppSettings s;
    s.load();
    const u32 revision = s.input_revision();
    fs::remove(ini);
    s.set<setting::perf_log>(1);
    expect(!fs::exists(ini), "a value the ini has writes nothing");
    expect(s.input_revision() == revision, "and changes no revision");
    s.set<setting::snap_refresh>(false); // its default, which the ini does not have
    expect(read_ini().find("snap_refresh") != std::string::npos, "a default the ini does not have is written");
    s.set<setting::trace_log>(1);
    expect(read_ini().find("trace_log=01") == std::string::npos, "another spelling of the value is written over");
    s.set<setting::perf_log>(2);
    expect(s.input_revision() != revision, "a new value changes the revision");

    // Over a launch's value: the file keeps the one set for good, also when the two are equal.
    for (const i32 chosen : {0, 3}) {
        write_ini("[settings]\nperf_log=1\n");
        AppSettings t;
        t.load();
        t.set_launch_value("settings", "perf_log", "0");
        t.save();
        AppSettings on_disk;
        on_disk.load();
        expect(on_disk.get<setting::perf_log>() == 1, "a launch's value stays out of the file");
        t.set<setting::perf_log>(chosen);
        expect(!t.is_launch_value("settings", "perf_log"), "a value set for good ends the launch's");
        on_disk.load();
        expect(on_disk.get<setting::perf_log>() == chosen, "the value set for good is in the file");
        t.drop_launch_values();
        expect(t.get<setting::perf_log>() == chosen, "and stays after the launch");
    }
}

// The [hotkeys] a new ini is given, as every version before wrote them.
static const char *const first_hotkeys =
    "[hotkeys]\nfast_forward=key:GraveAccent\nfullscreen=key:F11\nsave_state=key:F5\nload_state=key:F7\n"
    "prev_slot=key:F6\nnext_slot=key:F8\nscreenshot=key:F12\nrelease_mouse_capture=key:ScrollLock\n"
    "begin_keyboard_capture=key:Enter\ntoggle_input_capture=mouse:3\ntoggle_mouse_capture=none\npause=key:Space\n"
    "layout_cycle=none\nlayout_fav1=none\nlayout_fav2=none\nrecenter_head_tracking=none\nconsole_menu=key:Escape\n"
    "perf_overlay=key:F10\n[";

static void hotkeys_follow_the_text() {
    write_ini("");
    AppSettings s;
    s.load();
    s.save();
    std::string file = read_ini(), plain;
    for (const char c : file)
        if (c != '\r') plain += c;
    expect(plain.find(first_hotkeys) != std::string::npos, "a new ini's hotkeys", plain);
    for (size_t i = 0; i < hotkey_count; ++i) {
        const hotkey id = static_cast<hotkey>(i);
        expect(s.get(id).to_ini() == AppSettings::default_hotkey(id).to_ini(), "a hotkey at first", std::string(hotkey_rows[i].key));
    }

    // Every hotkey and every kind of input: what is set is read, saved, and read again from the file.
    const char *const inputs[] = {"key:F2", "mouse:4", "pad:7", "axis:4:+:0.50", "pad:3@0300aa#1:Some pad", "jbutton:5@0300aa#0:Stick",
                                  "jhat:1:Left@0300aa#0:Stick", "jaxis:2:-:0.00:full@0300aa#0:Stick", "none"};
    for (size_t i = 0; i < hotkey_count; ++i) {
        const hotkey id = static_cast<hotkey>(i);
        const std::string key(hotkey_rows[i].key);
        for (const char *const input : inputs) {
            const std::string before = s.get(static_cast<hotkey>((i + 1) % hotkey_count)).to_ini();
            s.set(id, Binding::from_ini(input));
            expect(s.get(id).to_ini() == input, "a hotkey just set", key + " " + input);
            expect(s.get(static_cast<hotkey>((i + 1) % hotkey_count)).to_ini() == before, "another is left alone", key);
            AppSettings on_disk;
            on_disk.load();
            expect(on_disk.get(id).to_ini() == input, "a hotkey in the file", key + " " + input);
        }
        fs::remove(ini);
        s.set(id, Binding{});
        expect(!fs::exists(ini), "the input it has writes nothing", key);
        s.reset(id);
        expect(s.get(id).to_ini() == AppSettings::default_hotkey(id).to_ini(), "a hotkey put back", key);
    }

    // A text that is no input is none, and is left as it is; a key that is no hotkey stays. The mouse-only toggle an
    // earlier version gave the Back button loses it to the combined one, once.
    write_ini("[hotkeys]\nunknown_one=key:A\ntoggle_mouse_capture=mouse:3\npause=key:NotAKey\nsave_state=\nlg_b=mouse:4\n");
    s.load();
    s.save();
    file = read_ini();
    expect(s.get(hotkey::pause).is_none() && s.get(hotkey::save_state).is_none(), "a text that is no input is none");
    for (const char *const kept : {"unknown_one=key:A", "pause=key:NotAKey", "save_state=", "toggle_mouse_capture=none", "toggle_input_capture=mouse:3"})
        expect(file.find(kept) != std::string::npos, "in the file", kept);
    s.set(hotkey::toggle_mouse_capture, Binding::make_mouse_button(3));
    s.load();
    expect(s.get(hotkey::toggle_mouse_capture).to_ini() == "mouse:3", "the mouse-only toggle loses its button only once");

    // A light gun's button: its own, or its mouse button while it has none.
    expect(s.get_lightgun_binding(hotkey::lg_b).to_ini() == "mouse:4", "a light gun's button that is set");
    expect(s.get_lightgun_binding(hotkey::lg_reload).to_ini() == "mouse:1", "a light gun's button that is not");

    // A copy has its own.
    AppSettings copy = s;
    s.set(hotkey::pause, Binding::make_keyboard(ImGuiKey_F9));
    expect(copy.get(hotkey::pause).is_none(), "a copy keeps its hotkeys");
    s = copy;
    expect(s.get(hotkey::pause).is_none(), "the copy put back");
}

// Another thread reads while this one sets.
static void any_thread_reads() {
    write_ini("[settings]\nsnap_refresh=0\n");
    AppSettings s;
    s.load();
    std::atomic<bool> stop{};
    std::atomic<u32> reads{}, wrong{};
    std::thread reader([&] {
        while (!stop.load()) {
            const i32 speed = s.get<setting::ff_speed>();
            if (speed != 800 && speed != 200) ++wrong;
            (void)s.get<setting::snap_refresh>();
            ++reads;
        }
    });
    while (!reads.load()) std::this_thread::yield();
    for (i32 i = 0; i < 40; ++i) {
        s.set<setting::snap_refresh>(i & 1);
        s.set<setting::ff_speed>(i & 1 ? 200 : 800);
        s.set_setting_int(("new_key_" + std::to_string(i)).c_str(), i);
    }
    stop = true;
    reader.join();
    expect(!wrong.load(), "a reader sees only values that were set");
}

int main() {
    ImGui::CreateContext();
    folder = fs::temp_directory_path() / ("emusyne-settings-test-" + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())));
    fs::remove_all(folder);
    fs::create_directories(folder);
#if defined(_WIN32)
    _putenv_s("APPDATA", folder.string().c_str());
#else
    setenv("HOME", folder.c_str(), 1);
    setenv("XDG_CONFIG_HOME", folder.c_str(), 1);
#endif
    ini = AppSettings().ini_path();
    expect(ini.string().rfind(folder.string(), 0) == 0, "the test's own folder", ini.string());
    if (failures) return 1;
    fs::create_directories(ini.parent_path());

    values_follow_the_text();
    values_follow_changes();
    setting_writes_as_by_name();
    a_load_uses_its_own_limit();
    what_is_kept_is_not_written();
    hotkeys_follow_the_text();
    any_thread_reads();

    fs::remove_all(folder);
    ImGui::DestroyContext();
    std::printf("settings: %s\n", failures ? "FAILED" : "all checks passed");
    return failures ? 1 : 0;
}
